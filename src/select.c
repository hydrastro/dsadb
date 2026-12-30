#include "internal.h"

#include <limits.h>
#include "jsonb.h"
#include <stdio.h>
#include <dsa/algorithms/hash.h>

/* All row and text references are borrowed under the statement's read guard. */
static db_status_t predicate(db_stmt_t *s, db_program_t *p, const db_value_t *row)
{
    return p ? db_test(s, p, row) : DB_ROW;
}

static db_status_t filter_prefix(db_stmt_t *s, db_stage_filter_t *filters, const db_value_t *row)
{
    db_status_t status;
    for (; filters; filters = filters->next) {
        status = predicate(s, filters->program, row);
        if (status == DB_DONE && s->profile) s->filtered_prefixes++;
        if (status != DB_ROW) return status;
    }
    return DB_ROW;
}

typedef struct db_join_hash {
    db_map_t heads;          /* Key -> first one-based row slot. */
    size_t key_width;
    size_t *next;                  /* One-based links, zero terminates a chain. */
    /* A lone key whose stored values are all INTEGERs: an open-addressed
     * table answers INTEGER probes, and heads is filled from it only when
     * a probe of another type needs the general comparison. */
    long *int_keys;
    size_t *int_heads;             /* One-based first slots; zero is empty. */
    unsigned long int_mask;
    int general;                   /* heads holds every key. */
} db_join_hash_t;

static void drop_join_hash(db_t *db, db_join_t *join)
{
    if (!join->hash) return;
    if (join->hash->general) db_map_destroy(&join->hash->heads);
    db_free(db, join->hash->next);
    db_free(db, join->hash->int_keys);
    db_free(db, join->hash->int_heads);
    db_free(db, join->hash);
    join->hash = NULL;
}

static db_table_t *join_input(db_join_t *join)
{
    return join->paged_rows ? join->paged_rows : join->table;
}

/* INTEGERs are 32-bit, so the low word identifies the key. */
static unsigned long int_bucket(long key, unsigned long mask)
{
    unsigned long h;
    h = (unsigned long)key & 0xFFFFFFFFUL;
    h ^= h >> 16;
    h = (h * 0x45D9F3BUL) & 0xFFFFFFFFUL;
    h ^= h >> 16;
    return h & mask;
}

/* The one-based head slot for key, or zero. */
static size_t int_find(const db_join_hash_t *hash, long key)
{
    unsigned long b;
    for (b = int_bucket(key, hash->int_mask); hash->int_heads[b]; b = (b + 1) & hash->int_mask)
        if (hash->int_keys[b] == key) return hash->int_heads[b];
    return 0;
}

/* The INTEGER table when every stored key is an INTEGER or a NULL that
 * matches nothing: DB_OK with it built, DB_DONE to use the general map. */
static db_status_t build_int_hash(db_stmt_t *s, db_join_t *join, db_join_hash_t *hash)
{
    const db_value_t *cell;
    db_table_t *input;
    size_t i, count, total;
    unsigned long size, b;
    if (join->key_count != 1 || join->keys->nulls_match || join->keys->approx) return DB_DONE;
    input = join_input(join);
    total = DB_VSIZE(&input->rows);
    count = 0;
    for (i = 0; i < total; i++) {
        const db_value_t *row;
        row = db_row_peek(s->db, input, db_slot(input, i), &join->held);
        if (!row) continue;
        cell = row + join->keys->right;
        if (cell->type == DB_INTEGER) count++;
        else if (cell->type != DB_NULL) return DB_DONE;
    }
    for (size = 16; size < count * 2; size *= 2)
        if (size > (unsigned long)(DB_NONE / 4 / sizeof(long))) return DB_DONE;
    hash->int_keys = (long *)db_alloc(s->db, size * sizeof(long));
    hash->int_heads = (size_t *)db_calloc(s->db, size, sizeof(size_t));
    if (!hash->int_keys || !hash->int_heads) return db_alloc_error(s->db);
    hash->int_mask = size - 1;
    /* Reverse insertion leaves each head at the key's first row. */
    i = total;
    while (i) {
        const db_value_t *row;
        long key;
        if (!(i & 1023) && DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        i--;
        row = db_row_peek(s->db, input, db_slot(input, i), &join->held);
        if (!row) continue;
        cell = row + join->keys->right;
        if (cell->type != DB_INTEGER) continue;
        key = cell->u.basic.integer;
        for (b = int_bucket(key, hash->int_mask); hash->int_heads[b] && hash->int_keys[b] != key;
             b = (b + 1) & hash->int_mask) {}
        if (hash->next) hash->next[i] = hash->int_heads[b];
        hash->int_keys[b] = key;
        hash->int_heads[b] = i + 1;
    }
    return DB_OK;
}

/* heads from the INTEGER table, for a probe whose type needs the general
 * comparison; the duplicate chains are already linked. */
static db_status_t general_heads(db_stmt_t *s, db_join_hash_t *hash)
{
    db_value_t key;
    size_t *head;
    unsigned long b;
    bool inserted;
    if (db_tuple_map(s, &hash->heads, &hash->key_width, sizeof(*head), DB_MAP_ROLE_JOIN) != DB_OK)
        return s->db->error.code;
    hash->general = 1;
    for (b = 0; b <= hash->int_mask; b++) {
        if (!hash->int_heads[b]) continue;
        db_value_clear(&key);
        key.type = DB_INTEGER;
        key.u.basic.integer = hash->int_keys[b];
        head = (size_t *)db_map_emplace(&hash->heads, &key, &inserted);
        if (!head) return db_alloc_error(s->db);
        *head = hash->int_heads[b];
    }
    return DB_OK;
}

void db_drop_join_hash(db_t *db, db_join_t *join) { drop_join_hash(db, join); }

void db_drop_join_hashes(db_stmt_t *s)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        db_join_t *join;
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        drop_join_hash(s->db, join);
        db_disk_join_close(s, join);
        db_disk_probe_close(s, join);
        db_free(s->db, join->right_matches);
        join->right_matches = NULL;
    }
}

/* Hash keys from either side share the same order and NULL rules. */
static const db_value_t *hash_key(const db_join_t *join, const db_value_t *row,
                                  int build, db_value_t *cells)
{
    const db_join_key_t *key;
    const db_value_t *cell;
    size_t n;
    n = 0;
    for (key = join->keys; key; key = key->next) {
        cell = row + (build ? key->right : key->left);
        if (!key->nulls_match && cell->type == DB_NULL) return NULL;
        if (key->approx && cell->type != DB_DOUBLE && cell->type != DB_NULL) {
            /* Both sides as the comparison reads them: 2^53 + 1 meets 2^53e0. */
            db_value_clear(&cells[n]);
            cells[n].type = DB_DOUBLE;
            cells[n].u.real = db_to_double(cell);
            n++;
            continue;
        }
        if (join->key_count == 1 && !key->collation) return cell;
        cells[n] = *cell;
        if (key->collation && cells[n].type == DB_TEXT) cells[n].zone = (short)(DB_COLLATE_TAG | key->collation);
        n++;
    }
    return cells;
}

static db_status_t build_join_hash(db_stmt_t *s, db_join_t *join)
{
    db_join_hash_t *hash;
    db_value_t *row;
    size_t i, *head;
    db_value_t cells[DB_MAX_COLUMNS];
    const db_value_t *key;
    bool inserted;
    hash = (db_join_hash_t *)db_calloc(s->db, 1, sizeof(*hash));
    join->hash = hash;
    if (!hash) return db_alloc_error(s->db);
    hash->key_width = join->key_count;
    i = ds_vec_size(&join_input(join)->rows);
    /* For an existence test on the hash key alone any representative
     * proves the match. Residual ON conditions still need duplicate chains. */
    if (i && (!join->hidden || (join->on && join->on->op != OP_EQ && join->on->op != OP_NOT_DISTINCT))) {
        hash->next = (size_t *)db_calloc(s->db, i, sizeof(*hash->next));
        if (!hash->next) return db_alloc_error(s->db);
    }
    if (i) {
        db_status_t status;
        status = build_int_hash(s, join, hash);
        if (status != DB_DONE) return status;
        db_free(s->db, hash->int_keys);
        db_free(s->db, hash->int_heads);
        hash->int_keys = NULL;
        hash->int_heads = NULL;
    }
    if (db_tuple_map(s, &hash->heads, &hash->key_width, sizeof(*head), DB_MAP_ROLE_JOIN) != DB_OK)
        return s->db->error.code;
    hash->general = 1;
    if (!i) return DB_OK;
    /* Reverse insertion preserves scan order within a duplicate-key chain. */
    while (i) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        i--;
        /* The map keeps the row's own cells: an evicted row comes back. */
        row = db_row_get(s->db, join_input(join), db_slot(join_input(join), i));
        if (!row) continue;
        key = hash_key(join, row, 1, cells);
        if (!key) continue;
        head = (size_t *)db_map_emplace(&hash->heads, key, &inserted);
        if (!head) return db_alloc_error(s->db);
        if (hash->next) hash->next[i] = inserted ? 0 : *head;
        *head = i + 1;
    }
    return DB_OK;
}

/* A new prefix of a join through the first columns of an index's ordered
 * view (plan.c, plan_prefix_probe): the window of the pairs with its
 * values, read by right_candidate. A NULL finds no row; a value the view
 * cannot bound, or a view without the memory to be read, leaves the
 * prefix to a scan of every row, ON deciding. */
static void join_window(db_stmt_t *s, db_join_t *join)
{
    db_value_t bounds[DSADB_ORDER_KEYS_MAX];
    db_index_t *ix;
    size_t k, first, end;
    ix = (db_index_t *)join->index_probe;
    for (k = 0; k < join->probe_prefix; k++) {
        bounds[k] = s->joined_row[join->unique_left[k]];
        if (bounds[k].type == DB_NULL) {
            join->position = DB_NONE;
            return;
        }
        if (!db_index_bound_usable(join->table, ix->columns[k], &bounds[k])) {
            join->unique_scanning = 1;
            return;
        }
    }
    if (db_index_order_ready(s->db, join->table, ix) != DB_OK) {
        db_clear_error(s->db);
        join->unique_scanning = 1;
        return;
    }
    join->stats.hash_probes++;
    first = db_index_order_find_prefix(ix, bounds, join->probe_prefix, 0, 0);
    end = db_index_order_find_prefix(ix, bounds, join->probe_prefix, 0, 1);
    if (first > end) first = end;
    db_index_cursor_open(ix, &join->prefix_cursor, first, end, 0, 0);
    join->position = 1;
}

static db_value_t *right_candidate(db_stmt_t *s, db_join_t *join, const db_value_t *row, size_t *slot)
{
    size_t i, *hit;
    db_key_t key;
    db_value_t *right, cells[DB_MAX_COLUMNS];
    const db_value_t *tuple;
    if (join->unique && !join->unique_scanning) {
        /* One probe of the UNIQUE key's map per prefix (plan.c). */
        db_value_t probe[DB_MAX_COLUMNS];
        const db_unique_t *u;
        size_t k;
        u = join->unique;
        if (join->position) return NULL;
        join->position = 1;
        for (k = 0; k < u->count; k++) {
            const db_column_t *column;
            int a, b;
            probe[k] = row[join->unique_left[k]];
            if (probe[k].type == DB_NULL) return NULL;
            /* The map finds a value under the key column's collation, and
             * numbers and datetimes of another type as equals. */
            if (db_collation_tag(&probe[k]) && (db_collation_tag(&probe[k]) & 0x7F) != u->collations[k]) break;
            column = (const db_column_t *)ds_vec_at(&join->table->columns, u->columns[k]);
            a = column->type;
            b = probe[k].type;
            if (a != b && !((a == DB_INTEGER || db_is_wide(a)) && (b == DB_INTEGER || db_is_wide(b))) &&
                !((a == DB_DATE || a == DB_TIMESTAMP) && (b == DB_DATE || b == DB_TIMESTAMP)))
                break;
        }
        if (k == u->count) {
            join->stats.hash_probes++;
            db_unique_tag(u, probe);
            hit = (size_t *)db_map_get(&u->map, probe);
            if (!hit) return NULL;
            *slot = *hit;
            db_row_mark(join_input(join), *hit);
            return (db_value_t *)db_row_peek(s->db, join_input(join), db_slot(join_input(join), *hit), &join->held);
        }
        /* Values its map cannot find (other types, collations): every row,
         * the ON condition deciding. */
        join->unique_scanning = 1;
        join->position = 0;
    }
    if (join->index_probe && join->probe_prefix && !join->unique_scanning) {
        /* The window join_window opened for this prefix. */
        size_t pos;
        int got;
        if (!join->position || join->position == DB_NONE) return NULL;
        while ((got = db_index_cursor_next(join->table, join->index_probe, &join->prefix_cursor, &pos)) > 0) {
            right = (db_value_t *)db_row_peek(s->db, join->table, db_slot(join->table, pos), &join->held);
            if (!right) continue;
            *slot = pos;
            db_row_mark(join->table, pos);
            return right;
        }
        if (got < 0) join->probe_failed = 1;
        join->position = DB_NONE;
        return NULL;
    }
    if (join->index_probe && !join->unique_scanning) {
        /* The chain of the prefix's key in the right table's index (plan.c,
         * plan_index_probe): position is 1 + the next slot to read, DB_NONE
         * once the chain is read. */
        const db_index_t *ix;
        db_value_t probe[DB_MAX_COLUMNS];
        size_t k, pos;
        ix = join->index_probe;
        if (join->position == DB_NONE) return NULL;
        for (k = 0; k < ix->count; k++) {
            probe[k] = row[join->unique_left[k]];
            if (probe[k].type == DB_NULL) return NULL;
        }
        pos = DB_NONE;
        if (join->position) pos = join->position - 1;
        else if (db_index_key_usable(join->table, ix->columns, ix->count, probe)) {
            unsigned long h;
            const size_t *head;
            join->stats.hash_probes++;
            h = db_tuple_hash(probe, ix->count);
            head = (const size_t *)db_map_get(&ix->chains.heads, &h);
            if (head) pos = *head;
        } else join->unique_scanning = 1;  /* Values the chains cannot find: every row, ON deciding. */
        while (!join->unique_scanning && pos != DB_NONE) {
            size_t next;
            next = ix->chains.next[pos];
            right = (db_value_t *)db_row_peek(s->db, join->table, db_slot(join->table, pos), &join->held);
            if (right) {
                /* A chain holds the keys of one hash: this key's rows. */
                for (k = 0; k < ix->count && !db_compare_values(&right[ix->columns[k]], &probe[k]); k++) {}
                if (k == ix->count) {
                    join->position = next == DB_NONE ? DB_NONE : next + 1;
                    *slot = pos;
                    db_row_mark(join->table, pos);
                    return right;
                }
            }
            pos = next;
        }
        if (!join->unique_scanning) {
            join->position = DB_NONE;
            return NULL;
        }
    }
    if (join->hash) {
        if (join->position == DB_NONE) return NULL;
        i = join->position;
        if (!i && join->hash->int_heads && row[join->keys->left].type == DB_INTEGER) {
            join->stats.hash_probes++;
            i = int_find(join->hash, row[join->keys->left].u.basic.integer);
            if (!i) return NULL;
        } else if (!i) {
            tuple = hash_key(join, row, 0, cells);
            if (!tuple || !join->hash->general) return NULL;
            join->stats.hash_probes++;
            hit = (size_t *)db_map_get(&join->hash->heads, tuple);
            if (!hit) return NULL;
            i = *hit;
        }
        i--;
        join->position = join->hash->next && join->hash->next[i] ? join->hash->next[i] : DB_NONE;
        *slot = i;
        return (db_value_t *)db_row_peek(s->db, join_input(join), db_slot(join_input(join), i), &join->held);
    }
    if (join->probe != DB_NONE && join->hash_column == DB_NONE) {
        if (row[join->probe].type == DB_DOUBLE) {
            /* A DOUBLE equals the integers that round to it: none, one,
             * or from 2^53 on a few neighbours, each probed in turn. */
            long first;
            size_t n;
            n = db_double_keys(row[join->probe].u.real, &first);
            while (join->position < n) {
                db_long_key((long)((unsigned long)first + join->position++), &key);
                hit = db_keymap_get(&join_input(join)->index, &key);
                if (!hit) continue;
                *slot = *hit;
                db_row_mark(join_input(join), *hit);
                right = (db_value_t *)db_row_peek(s->db, join_input(join), db_slot(join_input(join), *hit),
                                                  &join->held);
                if (right) return right;
            }
            return NULL;
        }
        if (join->position || row[join->probe].type == DB_NULL) return NULL;
        join->position = 1;
        if (!db_primary_key(&row[join->probe],&key)) return NULL;
        hit = db_keymap_get(&join_input(join)->index, &key);
        if (!hit) return NULL;
        *slot = *hit;
        db_row_mark(join_input(join), *hit);
        return (db_value_t *)db_row_peek(s->db, join_input(join), db_slot(join_input(join), *hit), &join->held);
    }
    while (join->position < ds_vec_size(&join_input(join)->rows)) {
        i = join->position++;
        right = (db_value_t *)db_row_peek(s->db, join_input(join), db_slot(join_input(join), i), &join->held);
        if (right) { *slot = i; return right; }
    }
    return NULL;
}

/* Rows in primary key order through the ordered key view; the key map
 * gives each key's slot and skips keys no longer stored. */
static db_status_t key_cursor_next(db_stmt_t *s, const db_value_t **row)
{
    const db_key_t *keys;
    size_t *slot, k, total;
    total = s->key_end - s->key_first;
    while (s->position < total) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        k = s->key_cursor > 0 ? s->key_first + s->position : s->key_end - 1 - s->position;
        s->position++;
        keys = (const db_key_t *)ds_vec_data(&s->table->key_order->keys);
        slot = db_keymap_get(&s->table->index, &keys[k]);
        if (!slot) continue;
        *row = db_row_peek(s->db, s->table, db_slot(s->table, *slot), &s->held);
        s->left_id = db_slot(s->table, *slot)->id;
        return DB_ROW;
    }
    return DB_DONE;
}

/* Rows in the order of a secondary index's first column, through its
 * ordered view (index.c). */
static db_status_t index_cursor_next(db_stmt_t *s, const db_value_t **row)
{
    char message[200];
    size_t slot;
    int got;
    if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
    got = db_index_cursor_next(s->table, s->order_index, &s->icursor, &slot);
    if (got < 0) {
        sprintf(message, "table %.63s changed during an ordered read of index %.63s", s->table->name,
                s->order_index->name);
        return db_fail(s->db, DB_STATE, 0, message);
    }
    if (!got) return DB_DONE;
    *row = db_row_peek(s->db, s->table, db_slot(s->table, slot), &s->held);
    s->left_id = db_slot(s->table, slot)->id;
    return DB_ROW;
}

static const void *heap_worst(db_stmt_t *s);

/* A full top-N set fed in index order: settled once the next value
 * differs from its last row's first key. Values arrive in ORDER BY order,
 * so that one comes after it, and so do all the rows left; with one key,
 * a tie cannot enter either, as earlier rows win ties. */
static int index_order_settled(db_stmt_t *s)
{
    const db_value_t *next, *worst;
    db_order_t *key;
    if (ds_vec_size(&s->order) == 1) return 1;
    /* A prefix range's order: the key after its equalities. */
    next = db_index_cursor_peek_key(s->order_index, &s->icursor,
                                    s->order_index == s->range_index && s->rare && s->rare->order_next ?
                                    s->rare->prefix : 0);
    if (!next) return 1;
    key = (db_order_t *)ds_vec_data(&s->order);
    worst = (const db_value_t *)heap_worst(s) + key->slot;
    return db_compare_values(next, worst) != 0;
}

/* From slots[i] to stop: the first row that the leading comparison
 * passes or leaves to db_test (a cell of another type), else stop. */
static size_t leading_next(const db_leading_t *lead, const db_row_slot_t *slots, size_t i, size_t stop)
{
    const unsigned char *pass;
    size_t column;
    long x, y;
    pass = lead->pass;
    column = lead->column;
    y = lead->value;
    if (lead->ranged) {
        const db_row_slot_t *at, *end;
        const db_value_t *a;
        unsigned long low, span;
        low = lead->low;
        span = lead->span;
        for (at = slots + i, end = slots + stop; at < end; at++) {
            if (!at->stored) continue;
            if (db_row_is_handle(at->stored)) break;
            a = at->stored + column;
            if (a->type != DB_INTEGER || (unsigned long)a->u.basic.integer - low <= span) break;
        }
        return (size_t)(at - slots);
    }
    for (; i < stop; i++) {
        const db_value_t *a;
        if (!slots[i].stored) continue;
        /* An evicted row (evict.c): the caller reads it and decides. */
        if (db_row_is_handle(slots[i].stored)) return i;
        a = slots[i].stored + column;
        if (a->type != DB_INTEGER) return i;
        x = a->u.basic.integer;
        if (pass[(x > y) - (x < y) + 1]) return i;
    }
    return stop;
}

/* An evicted row leading_next stopped at, read: 1 when the leading
 * comparison passes it, 0 when it fails it, -1 when db_test decides. */
static int leading_row(const db_leading_t *lead, const db_value_t *row)
{
    const db_value_t *a;
    long x;
    a = row + lead->column;
    if (a->type != DB_INTEGER) return -1;
    if (lead->ranged) return (unsigned long)a->u.basic.integer - lead->low <= lead->span;
    x = a->u.basic.integer;
    return lead->pass[(x > lead->value) - (x < lead->value) + 1] != 0;
}

/* A whole resident table in slot order: the common scan, decided once per
 * execution, reading the slots directly. */
static int plain_scan(const db_stmt_t *s)
{
    return !s->compound && s->table && !s->table->disk && !s->key_cursor && !s->series && !s->probe_list &&
           !s->range_active && !s->lookup && !s->lower_id && !s->upper_id && s->id_order >= 0 ? 1 : 2;
}

static db_status_t left_scan(db_stmt_t *s, const db_value_t **row)
{
    size_t first, total, i;
    db_table_t *input;
    if (s->plain_scan != 2) {
        if (!s->plain_scan) s->plain_scan = plain_scan(s);
        if (s->plain_scan == 1) {
            const db_row_slot_t *slots;
            input = s->left_copy ? s->left_copy : s->table;
            slots = (const db_row_slot_t *)DB_VDATA(&input->rows);
            total = DB_VSIZE(&input->rows);
            if (!s->leading_state && !s->joined_row)
                s->leading_state = s->predicate && !s->probe_exact && !s->profile &&
                                   db_test_leading(s, s->predicate, &s->lead) ? 1 : 2;
            /* Worker threads' marks (parallel.c) stand in for a leading
             * test that does not decide alone. */
            if (!s->position && !s->joined_row && s->predicate && !s->probe_exact && !ds_vec_size(&s->joins) &&
                !(s->leading_state == 1 && s->lead.decides) && db_parallel_scan(s, input, slots, total))
                s->leading_state = 2;
            if (s->leading_state == 1 && !s->joined_row) {
                /* Rows the WHERE's leading comparison rejects, unread. */
                while (s->position < total) {
                    size_t stop;
                    if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
                    stop = total - s->position > 4096 ? s->position + 4096 : total;
                    i = leading_next(&s->lead, slots, s->position, stop);
                    s->position = i;
                    if (i == stop) continue;
                    s->position++;
                    if (db_row_is_handle(slots[i].stored)) {
                        int passes;
                        *row = db_row_peek(s->db, input, &slots[i], &s->held);
                        passes = leading_row(&s->lead, *row);
                        if (!passes) continue;
                        s->left_id = slots[i].id;
                        if (passes > 0 && s->lead.decides) s->where_checked = 1;
                        return DB_ROW;
                    }
                    *row = slots[i].stored;
                    s->left_id = slots[i].id;
                    /* An INTEGER cell it passes passes a WHERE it decides. */
                    if (s->lead.decides && slots[i].stored[s->lead.column].type == DB_INTEGER) s->where_checked = 1;
                    return DB_ROW;
                }
                return DB_DONE;
            }
            /* A large table's WHERE decided by worker threads first
             * (parallel.c): rows it fails are passed over here, rows it
             * passes skip the test. */
            if (db_parallel_valid(s, input, slots, total) && !s->joined_row) {
                const unsigned char *marks;
                marks = s->parallel_marks;
                while (s->position < total) {
                    if (!(s->position & 4095) && DB_INTERRUPTED(s->db)) return DB_CANCELLED;
                    i = s->position++;
                    if (!marks[i] || !slots[i].stored) continue;
                    *row = db_row_peek(s->db, input, &slots[i], &s->held);
                    s->left_id = slots[i].id;
                    if (marks[i] == 1) s->where_checked = 1;
                    return DB_ROW;
                }
                return DB_DONE;
            }
            while (s->position < total) {
                const db_row_slot_t *slot;
                if (!(s->position & 255) && DB_INTERRUPTED(s->db)) return DB_CANCELLED;
                slot = &slots[s->position++];
                if (slot->stored) {
                    *row = db_row_peek(s->db, input, slot, &s->held);
                    s->left_id = slot->id;
                    return DB_ROW;
                }
            }
            return DB_DONE;
        }
    }
    if (s->compound) return db_set_next(s, row);
    if (s->table && s->table->disk && !(s->left_copy && s->range_active)) return db_disk_next(s, row);
    if (s->key_cursor) return s->index_cursor ? index_cursor_next(s, row) : key_cursor_next(s, row);
    if (s->series) {
        db_series_t *g;
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        g=s->series;
        if (g->done) return DB_DONE;
        if (g->temporal && g->direction) {
            /* Dates or timestamps by an interval. */
            db_value_t next;
            db_status_t status;
            g->cell[0] = g->value;
            if (g->ordinal_name) {
                size_t k;
                unsigned char *digits;
                digits=g->cell[1].u.num.pair;
                for (k=0;k<sizeof(g->cell[1].u.num.pair);k++) {
                    if (++digits[k]<100) break;
                    digits[k]=0;
                }
            }
            *row = g->cell;
            status = db_series_step(s, g, &next);
            if (status != DB_OK) {
                /* Past the years a datetime has: the end, unless the
                 * bound is infinite (PostgreSQL's, at its own end). */
                if (db_infinite(&g->limit)) return status;
                db_clear_error(s->db);
                g->done = 1;
            } else {
                g->value = next;
                g->done = g->direction > 0 ? db_compare_values(&g->value, &g->limit) > 0 :
                                             db_compare_values(&g->value, &g->limit) < 0;
            }
            return DB_ROW;
        }
        g->cell[0].type = g->type == DB_DATE ? DB_DATE : DB_INTEGER;
        if (g->type==DB_DATE) g->cell[0].u.temporal.day=g->current;
        else g->cell[0].u.basic.integer=g->current;
        if (g->type == DB_BIGINT) db_widen(&g->cell[0], DB_BIGINT);
        if (g->ordinal_name) {
            size_t k;
            unsigned char *digits;
            digits=g->cell[1].u.num.pair;
            for (k=0;k<sizeof(g->cell[1].u.num.pair);k++) {
                if (++digits[k]<100) break;
                digits[k]=0;
            }
        }
        *row=g->cell;
        if (g->type == DB_BIGINT ? (g->step > 0 && g->current > LONG_MAX - g->step) ||
                                   (g->step < 0 && g->current < LONG_MIN - g->step) :
            (g->step>0 && g->current>DB_INTEGER_MAX-g->step) ||
            (g->step<0 && g->current<DB_INTEGER_MIN-g->step)) g->done=1;
        else {
            g->current+=g->step;
            g->done=g->step>0 ? g->current>g->stop : g->current<g->stop;
        }
        return DB_ROW;
    }
    first = 0;
    input = s->left_copy ? s->left_copy : s->table;
    total = input ? ds_vec_size(&input->rows) : 1;
    /* A DOUBLE key that several integer keys round to: every row, the
     * WHERE deciding (scan_fallback). */
    if (s->scan_fallback) {}
    else if (s->probe_list || s->range_active) total=s->probe_count;
    else if (s->lookup) total = s->point_row == DB_NONE ? 0 : 1;
    else if (s->lower_id || s->upper_id) {
        first = s->scan_first;
        total = s->scan_end - first;
    }
    while (s->position < total) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        if (s->scan_fallback) i = s->position;
        else if (s->probe_list || s->range_active) i=s->probe_slots[s->id_order<0 ? total-1-s->position : s->position];
        else if (s->lookup) i = s->point_row;
        else if (s->id_order < 0) i = first + (total - 1 - s->position);
        else i = first + s->position;
        s->position++;
        *row = input ? db_row_peek(s->db, input, db_slot(input, i), &s->held) : NULL;
        if (!input || *row) {
            s->left_id = input ? db_slot(input, i)->id : 0;
            return DB_ROW;
        }
    }
    return DB_DONE;
}

/* A recursive WITH query read a part at a time (db.c, db_recursion_more):
 * the plain scan takes the next iteration's rows at the end of those it
 * has; any other scan reads them all first. */
static db_status_t left_next(db_stmt_t *s, const db_value_t **row)
{
    db_status_t status;
    if (!s->left_derived || !s->left_derived->lazy || s->table != s->left_derived->table) return left_scan(s, row);
    if (!s->plain_scan) s->plain_scan = plain_scan(s);
    for (;;) {
        if (s->plain_scan != 1 || s->left_copy) {
            do status = db_recursion_more(s, s->left_derived);
            while (status == DB_ROW);
            if (status != DB_DONE) return status;
            return left_scan(s, row);
        }
        status = left_scan(s, row);
        if (status != DB_DONE) return status;
        status = db_recursion_more(s, s->left_derived);
        if (status != DB_ROW) return status;
    }
}

static int named_keys_match(db_join_t *join, const db_value_t *prefix, const db_value_t *right)
{
    db_join_key_t *key;
    for (key = join->keys; key; key = key->next) {
        if (prefix[key->left].type == DB_NULL || right[key->right].type == DB_NULL ||
            db_compare_values(prefix + key->left, right + key->right) != 0) return 0;
    }
    return 1;
}

static void fill_merged_keys(db_join_t *join, db_value_t *row)
{
    db_join_key_t *key;
    if (!join->natural && !join->using_columns) return;
    for (key = join->keys; key; key = key->next) {
        if (key->merged == DB_NONE) continue;
        row[key->merged] = row[key->left].type != DB_NULL && join->kind != JOIN_RIGHT ?
                           row[key->left] : row[join->start + key->right];
        db_widen(&row[key->merged], key->merged_type);
    }
}

/* A dense materialized row ordinal or a physical page ordinal can index the
 * bitmap. A preserving stage chooses one representation before its first hit. */
static db_status_t next_unmatched(db_stmt_t *s, db_join_t *join, const db_value_t **row)
{
    size_t slot;
    db_status_t status;
    db_table_t *input;
    if (join->table->disk && !join->paged_rows) join->streaming = 1;
    input = join_input(join);
    for (;;) {
        if (join->streaming) {
            status = db_disk_join_next(s, join, DB_NONE, row, &slot);
            if (status != DB_ROW) {
                db_disk_join_close(s, join);
                return status;
            }
        } else {
            if (join->unmatched_position >= ds_vec_size(&input->rows)) return DB_DONE;
            slot = join->unmatched_position++;
            *row = db_row_peek(s->db, input, db_slot(input, slot), &join->held);
            if (!*row) continue;
            join->current_id = db_slot(input, slot)->id;
        }
        if (!join->right_matches || !(join->right_matches[slot/8] & (1U << (slot%8))))
            return DB_ROW;
    }
}

/* Drain right-preserving stages left to right. Each unmatched row supplies
 * a complete prefix to the remaining join stages. join_floor prevents
 * backtracking into the synthetic prefix after its suffix is exhausted. */
static db_status_t unmatched_right(db_stmt_t *s)
{
    size_t i;
    db_join_t *j;
    const db_value_t *row;
    db_status_t status;
    while (s->drain_join < ds_vec_size(&s->joins)) {
        j = (db_join_t *)ds_vec_at(&s->joins, s->drain_join);
        if (j->kind == JOIN_RIGHT || j->kind == JOIN_FULL) {
            if (j->lateral_stale && j->lateral_refs && !j->right_matches && !j->unmatched_position) {
                /* No left row read the input of this execution (a FULL
                 * JOIN of an empty UNNEST and the outer row's): its rows
                 * now, every one unmatched. Reading only the enclosing
                 * query's row, a fresh read gives what one would have. */
                status = db_lateral_source(s, j);
                if (status != DB_OK) return status;
                j->lateral_stale = 0;
            }
            status = next_unmatched(s, j, &row);
            if (status == DB_ROW) {
                s->left_id = 0;
                for (i = 0; i < s->drain_join; i++)
                    ((db_join_t *)ds_vec_at(&s->joins, i))->current_id = 0;
                memset(s->joined_row, 0, j->start * sizeof(*row));
                memcpy(s->joined_row+j->start, row, j->width * sizeof(*row));
                fill_merged_keys(j, s->joined_row);
                s->join_floor = s->drain_join+1;
                s->join_depth = s->join_floor;
                return DB_ROW;
            }
            if (status != DB_DONE) return status;
        }
        s->drain_join++;
    }
    return DB_DONE;
}

/* Ordered page intervals narrow a primary-key join probe to at most one
 * block. Repeated probes in that block share its projected rows and index. */
static db_status_t next_candidate(db_stmt_t *s, db_join_t *join,
                                  const db_value_t **row, size_t *slot)
{
    size_t block, bytes_per_row;
    const db_value_t *key;
    db_value_t exact;
    db_status_t status;
    if (join->table->disk) {
        block = DB_NONE;
        if (join->page_probe && !join->page_reader) {
            if (join->position) return DB_DONE;
            key = s->joined_row + join->probe;
            if (key->type == DB_NULL) return DB_DONE;
            if (key->type == DB_DOUBLE) {
                /* The integer a DOUBLE equals, probed as itself; none for a
                 * fraction; from 2^53 on several neighbours, so every row
                 * streams by and ON decides. */
                db_key_t k;
                int found;
                found = db_probe_key(key, &k);
                if (!found) return DB_DONE;
                if (found < 0) {
                    join->streaming = 1;
                    return db_disk_join_next(s, join, DB_NONE, row, slot);
                }
                db_decode_bigint(&k, &exact);
                key = &exact;
            }
            if (db_disk_indexed(join->table)) {
                status = db_disk_probe(s, join, DB_NONE, key, row, slot);
                if (status != DB_OK) {
                    if (status == DB_ROW || status == DB_DONE) join->position = 1;
                    return status;
                }
                /* A value outside the integer codec still needs its ON comparison. */
                join->streaming = 1;
                return db_disk_join_next(s, join, DB_NONE, row, slot);
            }
            block = db_disk_key_block(join->table, key);
            if (block == DB_NONE) return DB_DONE;
            /* The block cache answers without copying the block. */
            if (!join->streaming && join->kind != JOIN_RIGHT && join->kind != JOIN_FULL) {
                status = db_disk_probe(s, join, block, key, row, slot);
                if (status == DB_ROW || status == DB_DONE) {
                    join->position = 1;
                    return status;
                }
                if (status != DB_OK) return status;
            }
        }
        if (!join->paged_rows && !join->page_probe) {
            bytes_per_row = join->width * sizeof(db_value_t) + sizeof(db_row_slot_t);
            if (s->db->block_bytes && db_disk_count(join->table) <= DB_NONE / bytes_per_row)
                db_release_blocks(s->db, db_disk_count(join->table) * bytes_per_row);
            if (db_disk_count(join->table) > db_memory_room(s->db) / bytes_per_row)
                join->streaming = 1;
        }
        if (!join->streaming) {
            status = db_disk_join_rows(s, join, block);
            if (status == DB_LIMIT) {
                join->streaming = 1;
                db_clear_error(s->db);
            } else if (status != DB_OK) return status;
        }
        if (join->streaming)
            return db_disk_join_next(s, join, block, row, slot);
    }
    if (join->hash_column != DB_NONE && !join->hash && !join->scan_only && !join->unique && !join->index_probe) {
        status = build_join_hash(s, join);
        if (status == DB_LIMIT) {
            drop_join_hash(s->db, join);
            join->scan_only = 1;
            join->stats.hash_fallbacks++;
            db_clear_error(s->db);
        } else if (status != DB_OK) return status;
        else join->stats.hash_builds++;
    }
    if (join->hash && !join->hash->general && !join->position) {
        const db_value_t *probe;
        probe = s->joined_row + join->keys->left;
        if (probe->type != DB_INTEGER && probe->type != DB_NULL) {
            status = general_heads(s, join->hash);
            if (status != DB_OK) return status;
        }
    }
    /* SERIALIZABLE (ssi.c): a primary-key probe holds the key it reads. */
    if (s->db->ssi && !join->hash && join->probe != DB_NONE && join->hash_column == DB_NONE && !join->position)
        db_ssi_read_primary(s->db, join->table, s->joined_row + join->probe);
    if (join->index_probe && join->probe_prefix && !join->position && !join->unique_scanning) join_window(s, join);
    *row = right_candidate(s, join, s->joined_row, slot);
    if (join->probe_failed) {
        join->probe_failed = 0;
        return db_fail(s->db, DB_STATE, 0, "a table changed during a join through its index");
    }
    if (!*row) return DB_DONE;
    join->current_id = db_slot(join_input(join), *slot)->id;
    return DB_ROW;
}

/* The probe values of computed join keys for the current prefix. An
 * empty resident right input needs none: nothing can match. */
static db_status_t compute_keys(db_stmt_t *s, db_join_t *join)
{
    db_join_computed_t *computed;
    db_table_t *input;
    db_status_t status;
    input = join_input(join);
    for (computed = join->computed; computed; computed = computed->next) {
        if (!join->table->disk && ds_vec_size(&input->rows) == input->holes) {
            db_value_clear(&s->joined_row[computed->slot]);
            continue;
        }
        status = db_eval(s, computed->program, s->joined_row, &s->joined_row[computed->slot]);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* Resume the deepest join after a yield. A LEFT input can produce exactly
 * one null-extended row after all its right candidates fail ON. WHERE is
 * evaluated after ON matching and null extension for each required prefix. */
static db_status_t joined_next(db_stmt_t *s, const db_value_t **out)
{
    db_join_t *join;
    const db_value_t *row;
    db_value_t *dest;
    db_status_t status;
    size_t slot, count;
    slot = 0;
    for (;;) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        if (s->join_depth == s->join_floor) {
            if (s->plain_scan == 1 && s->left_filters && !s->left_filters->next && !s->profile &&
                !s->limit_left_id) {
                /* A resident left table in slot order under one filter:
                 * the rows it rejects pass without a call per row. */
                const db_row_slot_t *slots, *cell;
                const db_value_t *current;
                db_table_t *input;
                size_t total;
                input = s->left_copy ? s->left_copy : s->table;
                slots = (const db_row_slot_t *)DB_VDATA(&input->rows);
                total = DB_VSIZE(&input->rows);
                status = DB_DONE;
                row = NULL;
                if (!s->leading_state)
                    s->leading_state = db_test_leading(s, s->left_filters->program, &s->lead) ? 1 : 2;
                while (s->position < total) {
                    if (s->leading_state == 1) {
                        /* Rows the filter's leading comparison rejects, unread. */
                        size_t stop, at;
                        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
                        stop = total - s->position > 4096 ? s->position + 4096 : total;
                        at = leading_next(&s->lead, slots, s->position, stop);
                        s->position = at;
                        if (at == stop) continue;
                        cell = &slots[s->position++];
                        s->left_id = cell->id;
                        current = db_row_peek(s->db, input, cell, &s->held);
                        if (db_row_is_handle(cell->stored)) {
                            int passes;
                            passes = leading_row(&s->lead, current);
                            if (!passes) continue;
                            if (passes > 0 && s->lead.decides) {
                                row = current;
                                status = DB_ROW;
                                break;
                            }
                        } else if (s->lead.decides && current[s->lead.column].type == DB_INTEGER) {
                            row = current;
                            status = DB_ROW;
                            break;
                        }
                    } else {
                        if (!(s->position & 255) && DB_INTERRUPTED(s->db)) return DB_CANCELLED;
                        cell = &slots[s->position++];
                        if (!cell->stored) continue;
                        s->left_id = cell->id;
                        current = db_row_peek(s->db, input, cell, &s->held);
                    }
                    status = db_test(s, s->left_filters->program, current);
                    if (status == DB_ROW) {
                        row = current;
                        break;
                    }
                    if (status != DB_DONE) return status;
                }
            } else {
                status = left_next(s, &row);
                if (status == DB_ROW) {
                    if (s->limit_left_id && s->left_id != s->limit_left_id) {
                        s->ties_done = 1;
                        return DB_DONE;
                    }
                    if (s->left_filters) {
                        status = filter_prefix(s, s->left_filters, row);
                        if (status == DB_DONE) continue;
                        if (status != DB_ROW) return status;
                    }
                }
            }
            if (status == DB_ROW) {
                memcpy(s->joined_row, row, s->left_width * sizeof(*row));
            } else {
                if (status != DB_DONE || !s->preserves_right) return status;
                status = unmatched_right(s);
                if (status != DB_ROW) return status;
                if (s->join_floor == ds_vec_size(&s->joins)) { *out = s->joined_row; return DB_ROW; }
            }
            s->join_depth++;
        }
        join = (db_join_t *)DB_VDATA(&s->joins) + (s->join_depth - 1);
        dest = s->joined_row + join->start;
        row = NULL;
        if ((join->kind == JOIN_INNER || join->kind == JOIN_CROSS) && s->join_depth == DB_VSIZE(&s->joins) &&
            join->probe == DB_NONE && !join->hash && (join->hash_column == DB_NONE || join->scan_only) &&
            !join->lateral_refs && !join->keyed_active && !join->computed && !join->natural &&
            !join->using_columns && !join->output_filters && !join->table->disk && !join->paged_rows &&
            !join->extended) {
            /* The last join scans a resident table: a tight loop over its
             * rows, applying the ON condition and, when nothing else runs
             * between rows, the WHERE. */
            const db_row_slot_t *slots;
            int where;
            where = s->predicate && !s->probe_exact && !s->hash_view && !s->group_cursor && !s->hashing_groups &&
                    !s->transient_rows;
            slots = (const db_row_slot_t *)DB_VDATA(&join->table->rows);
            while (join->position < DB_VSIZE(&join->table->rows)) {
                const db_row_slot_t *candidate;
                candidate = &slots[join->position++];
                if (!candidate->stored) continue;
                if (!(join->position & 255) && DB_INTERRUPTED(s->db)) return DB_CANCELLED;
                join->stats.candidates++;
                memcpy(dest, db_row_peek(s->db, join->table, candidate, &join->held), join->width * sizeof(*dest));
                /* ROW_ID() of this input reads the candidate's. */
                join->current_id = candidate->id;
                if (join->predicate) {
                    status = predicate(s, join->predicate, s->joined_row);
                    if (status == DB_DONE) continue;
                    if (status != DB_ROW) return status;
                }
                join->stats.matches++;
                join->matched = 1;
                if (where) {
                    status = predicate(s, s->predicate, s->joined_row);
                    if (status == DB_DONE) continue;
                    if (status != DB_ROW) return status;
                    s->where_checked = 1;
                }
                *out = s->joined_row;
                return DB_ROW;
            }
            join->position = 0;
            join->unique_scanning = 0;
            join->matched = join->extended = 0;
            join->lateral_stale = 1;
            s->join_depth--;
            continue;
        }
        if (join->lateral_stale && join->lateral_refs) {
            status = db_lateral_source(s, join);
            if (status != DB_OK) return status;
            join->lateral_stale = 0;
        } else if (join->lateral_stale && join->keyed_active) {
            status = db_keyed_source(s, join);
            if (status != DB_OK) return status;
            join->lateral_stale = 0;
        }
        if (join->computed && !join->position && !join->extended) {
            status = compute_keys(s, join);
            if (status != DB_OK) return status;
        }
        if (!join->extended && (join->probe == DB_NONE || join->nulls_match ||
                               s->joined_row[join->probe].type != DB_NULL)) {
            status = next_candidate(s, join, &row, &slot);
            if (status != DB_ROW && status != DB_DONE) return status;
            if (status == DB_DONE) row = NULL;
        }
        if (row) {
            join->stats.candidates++;
            if ((join->natural || join->using_columns) && !join->hash &&
                !named_keys_match(join, s->joined_row, row)) continue;
            memcpy(dest, row, join->width * sizeof(*row));
            /* The probe matched equal keys; for two INTEGERs that is the
             * equality's answer. Other types (arrays with NULL elements,
             * padded text) keep the ON condition's own verdict. */
            status = join->keys_decide && !join->scan_only && !join->table->disk &&
                     (join->hash || (join->probe != DB_NONE && join->hash_column == DB_NONE)) &&
                     s->joined_row[join->keys->left].type == DB_INTEGER &&
                     dest[join->keys->right].type == DB_INTEGER ? DB_ROW :
                     predicate(s, join->predicate, s->joined_row);
            if (status == DB_DONE) continue;
            if (status != DB_ROW) return status;
            if (join->kind == JOIN_RIGHT || join->kind == JOIN_FULL) {
                if (!join->right_matches) {
                    count = join->streaming ? db_disk_slots(join->table) :
                            ds_vec_size(&join_input(join)->rows);
                    join->right_matches = (unsigned char *)db_calloc(s->db, count/8 + (count%8 != 0), 1);
                    if (!join->right_matches) return db_alloc_error(s->db);
                }
                join->right_matches[slot/8] |= (unsigned char)(1U << (slot%8));
            }
            join->stats.matches++;
            join->matched = 1;
            if (join->kind == JOIN_SEMI || join->kind == JOIN_ANTI) {
                /* No right values survive this stage, including borrowed
                 * page-backed text. Stop probing this prefix on its first match. */
                memset(dest, 0, join->width * sizeof(*dest));
                join->current_id = 0;
                join->extended = 1;
                if (join->kind == JOIN_ANTI) continue;
            }
        } else if ((join->kind == JOIN_LEFT || join->kind == JOIN_FULL || join->kind == JOIN_ANTI) && !join->matched && !join->extended) {
            memset(dest, 0, join->width * sizeof(*dest));
            join->extended = 1;
            join->current_id = 0;
        } else {
            if (join->page_reader) db_disk_join_close(s, join);
            join->position = 0;
            join->unique_scanning = 0;
            join->matched = join->extended = 0;
            join->lateral_stale = 1;
            s->join_depth--;
            continue;
        }
        if (join->natural || join->using_columns) fill_merged_keys(join, s->joined_row);
        if (join->output_filters) {
            status = filter_prefix(s, join->output_filters, s->joined_row);
            if (status == DB_DONE) continue;
            if (status != DB_ROW) return status;
        }
        if (s->join_depth == DB_VSIZE(&s->joins)) {
            *out = s->joined_row;
            return DB_ROW;
        }
        s->join_depth++;
    }
}

/* ---- SELECT ... FOR UPDATE (concurrency.c) ------------------------------
 * A locking clause's rows are found by id (slots are in id order). SKIP
 * LOCKED leaves a row out as WHERE would, before ORDER BY and LIMIT see
 * it; the rows the query returns are locked as they are emitted, in
 * order, which waits (DB_BUSY) or fails (NOWAIT) on another's lock. */
static size_t slot_of(const db_table_t *t, unsigned long id)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = ds_vec_size((ds_vec_t *)&t->rows);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (db_slot((db_table_t *)t, mid)->id < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < ds_vec_size((ds_vec_t *)&t->rows) && db_slot((db_table_t *)t, lo)->id == id ? lo : DB_NONE;
}

/* The locked table k (0 the first FROM item, else join k - 1) and its
 * current row's id: from a hidden slot of a buffered row, or the scan. */
static const db_table_t *locked_row(db_stmt_t *s, size_t k, const db_value_t *row, unsigned long *id)
{
    if (!k) {
        if (!s->lock_left || !s->table) return NULL;
        *id = row ? (unsigned long)row[s->lock_slot].u.basic.integer : s->left_id;
        return s->table;
    } else {
        const db_join_t *join;
        join = (const db_join_t *)ds_vec_at(&s->joins, k - 1);
        if (!join->lock || !join->table) return NULL;
        *id = row ? (unsigned long)row[s->lock_slot + k].u.basic.integer : join->current_id;
        return join->table;
    }
}

/* SKIP LOCKED: whether another transaction holds one of the row's rows. */
static int skip_locked(db_stmt_t *s)
{
    size_t k;
    if (s->lock_wait != 2 || !s->lock_mode || !s->lock_running || !s->db->parked) return 0;
    for (k = 0; k <= ds_vec_size(&s->joins); k++) {
        const db_table_t *t;
        unsigned long id;
        size_t slot;
        t = locked_row(s, k, NULL, &id);
        if (!t || !id) continue;
        slot = slot_of(t, id);
        if (slot != DB_NONE && db_row_holder(s->db, t, slot, s->lock_mode)) return 1;
    }
    return 0;
}

/* The emitted row's rows locked; DB_DONE leaves it out (SKIP LOCKED). */
static db_status_t lock_emitted(db_stmt_t *s, const db_value_t *row)
{
    size_t k;
    int skipped;
    db_status_t status;
    for (k = 0; k <= ds_vec_size(&s->joins); k++) {
        const db_table_t *t;
        unsigned long id;
        size_t slot;
        t = locked_row(s, k, row, &id);
        if (!t || !id) continue;
        slot = slot_of(t, id);
        if (slot == DB_NONE) continue;
        status = db_row_lock(s->db, t, slot, s->lock_mode, s->lock_wait, &skipped);
        if (status != DB_OK) return status;
        if (skipped) return DB_DONE;
    }
    return DB_OK;
}

static db_status_t source_next(db_stmt_t *s, const db_value_t **out)
{
    db_status_t status;
    do {
        if (s->group_cursor || s->hashing_groups || (s->transient_rows && !s->hash_view)) db_rewind_text(s);
        status = s->joined_row ? joined_next(s, out) : left_next(s, out);
        if (status != DB_ROW) return status;
        if (!s->scan_fallback &&
            (s->probe_exact || (s->range_active && s->range_decides && !s->pushed_active && !s->joined_row))) {
            status = skip_locked(s) ? DB_DONE : DB_ROW;
            continue;
        }
        if (s->where_checked) {
            s->where_checked = 0;
            status = skip_locked(s) ? DB_DONE : DB_ROW;
            continue;
        }
        status = predicate(s, s->predicate, *out);
        if (status == DB_ROW && skip_locked(s)) status = DB_DONE;
    } while (status == DB_DONE);
    /* Every row that goes on, however its WHERE was decided: one a key
     * range or the leading test passed too. */
    if (status == DB_ROW && s->hash_view) {
        size_t i;
        memcpy(s->hash_view, *out, s->input_width * sizeof(**out));
        for (i = 0; i < s->input_width; i++) {
            db_value_t *v;
            char *text;
            v = &s->hash_view[i];
            if (!db_is_string(v->type)) continue;
            text = (char *)db_text_alloc(s, v->u.basic.text.size + 1);
            if (!text) return db_alloc_error(s->db);
            memcpy(text, v->u.basic.text.data, v->u.basic.text.size);
            v->u.basic.text.data = text;
        }
        *out = s->hash_view;
    }
    return status;
}

static db_status_t project(db_stmt_t *s, size_t i, const db_value_t *row, db_value_t *out)
{
    db_projection_t *p;
    p = (db_projection_t *)DB_VDATA(&s->projections) + i;
    return db_eval(s, p->program, row, out);
}

static db_status_t project_list(db_stmt_t *s, const db_value_t *row, db_value_t *values, size_t computed)
{
    size_t i;
    db_status_t status;
    for (i = 0; i < DB_VSIZE(&s->projections); i++) {
        if (i == computed) continue;
        status = project(s, i, row, &values[i]);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* Return ROW for a new tuple and DONE for one already in the set. */
static db_status_t admit(db_stmt_t *s, db_map_t *set, const db_value_t *tuple)
{
    ds_status_t status;
    if (db_map_contains(set, tuple)) return DB_DONE;
    status = db_map_insert(set, tuple, NULL);
    return status == DS_OK ? DB_ROW : db_alloc_error(s->db);
}

/* The top-N set. A grouped top-N tuple carries its text allocation after
 * the packed cells: eviction releases it, and fetching hands it to the
 * public batch. Swapping pool slots rather than tuples keeps each heap
 * step to one word, and a full set replaces its largest tuple in place. */
static char *best_tuple(const db_stmt_t *s, size_t slot)
{
    return s->best_pool + slot * s->best_bytes;
}

static int order_keys(const void *a, const void *b, db_stmt_t *s);

/* The ORDER BY, then arrival: ties leave in the order they came. A top-N
 * set never sorts DISTINCT output, so the keys alone order it. */
static int best_compare(db_stmt_t *s, size_t a, size_t b)
{
    const db_value_t *x, *y, *p, *q;
    const db_order_t *order;
    size_t i, n;
    int cmp;
    x = (const db_value_t *)best_tuple(s, a);
    y = (const db_value_t *)best_tuple(s, b);
    order = (const db_order_t *)DB_VDATA(&s->order);
    n = DB_VSIZE(&s->order);
    /* INTEGER keys inline; any other pair takes order_keys from the start. */
    for (i = 0; i < n; i++) {
        p = x + order[i].slot;
        q = y + order[i].slot;
        if (p->type != DB_INTEGER || q->type != DB_INTEGER) {
            cmp = order_keys(x, y, s);
            if (cmp) return cmp;
            break;
        }
        if (p->u.basic.integer != q->u.basic.integer) {
            cmp = p->u.basic.integer < q->u.basic.integer ? -1 : 1;
            return order[i].descending ? -cmp : cmp;
        }
    }
    return s->best_seq[a] < s->best_seq[b] ? -1 : s->best_seq[a] > s->best_seq[b];
}

static void best_sift_down(db_stmt_t *s, size_t i, size_t n)
{
    size_t child, item;
    item = s->best_heap[i];
    for (;;) {
        child = 2 * i + 1;
        if (child >= n) break;
        if (child + 1 < n && best_compare(s, s->best_heap[child + 1], s->best_heap[child]) > 0) child++;
        if (best_compare(s, s->best_heap[child], item) <= 0) break;
        s->best_heap[i] = s->best_heap[child];
        i = child;
    }
    s->best_heap[i] = item;
}

/* heap[0] replaced: Floyd's way, the larger children rise along one path
 * to a leaf (one comparison a level), then the newcomer climbs back to
 * its place, which is usually near the bottom. */
static void best_replace_top(db_stmt_t *s, size_t n)
{
    size_t i, child, parent, item;
    item = s->best_heap[0];
    i = 0;
    while ((child = 2 * i + 1) < n) {
        if (child + 1 < n && best_compare(s, s->best_heap[child + 1], s->best_heap[child]) > 0) child++;
        s->best_heap[i] = s->best_heap[child];
        i = child;
    }
    while (i) {
        parent = (i - 1) / 2;
        if (best_compare(s, s->best_heap[parent], item) >= 0) break;
        s->best_heap[i] = s->best_heap[parent];
        i = parent;
    }
    s->best_heap[i] = item;
}

static void best_sift_up(db_stmt_t *s, size_t i)
{
    size_t parent, item;
    item = s->best_heap[i];
    while (i) {
        parent = (i - 1) / 2;
        if (best_compare(s, s->best_heap[parent], item) >= 0) break;
        s->best_heap[i] = s->best_heap[parent];
        i = parent;
    }
    s->best_heap[i] = item;
}

/* The largest tuple of the set. */
static const void *heap_worst(db_stmt_t *s)
{
    return best_tuple(s, s->best_heap[0]);
}

static db_text_block_t *best_text(db_stmt_t *s, size_t slot)
{
    db_text_block_t *text;
    text = NULL;
    if (s->owns_heap_text) memcpy(&text, best_tuple(s, slot) + s->results.elem_size, sizeof(text));
    return text;
}

static db_status_t grow_best(db_stmt_t *s)
{
    size_t room;
    char *pool;
    size_t *heap;
    unsigned long *seq;
    room = s->best_room ? s->best_room * 2 : 16;
    if (room > s->keep || room < s->best_room) room = s->keep;
    if (room > DB_NONE / s->best_bytes) return db_fail(s->db, DB_LIMIT, 0, "top-N set too large");
    pool = (char *)db_alloc(s->db, room * s->best_bytes);
    heap = (size_t *)db_alloc(s->db, room * sizeof(*heap));
    seq = (unsigned long *)db_alloc(s->db, room * sizeof(*seq));
    if (!pool || !heap || !seq) {
        db_free(s->db, pool);
        db_free(s->db, heap);
        db_free(s->db, seq);
        return db_alloc_error(s->db);
    }
    if (s->best_count) {
        memcpy(pool, s->best_pool, s->best_count * s->best_bytes);
        memcpy(heap, s->best_heap, s->best_count * sizeof(*heap));
        memcpy(seq, s->best_seq, s->best_count * sizeof(*seq));
    }
    db_free(s->db, s->best_pool);
    db_free(s->db, s->best_heap);
    db_free(s->db, s->best_seq);
    s->best_pool = pool;
    s->best_heap = heap;
    s->best_seq = seq;
    s->best_room = room;
    s->search_stats.heap_bytes = room * (s->best_bytes + sizeof(*heap) + sizeof(*seq));
    return DB_OK;
}

/* After the input: the slots in ascending order, read from best_next. */
static void sort_best(db_stmt_t *s)
{
    size_t n, top;
    for (n = s->best_count; n > 1; n--) {
        top = s->best_heap[0];
        s->best_heap[0] = s->best_heap[n - 1];
        s->best_heap[n - 1] = top;
        best_sift_down(s, 0, n - 1);
    }
    s->best_next = 0;
}

/* The next tuple in order: into the candidate with its text for the batch,
 * or dropped for OFFSET. */
static void pop_best(db_stmt_t *s, int emit)
{
    db_text_block_t *text;
    size_t slot;
    slot = s->best_heap[s->best_next++];
    text = best_text(s, slot);
    if (emit) memcpy(s->candidate, best_tuple(s, slot), s->best_bytes);
    if (!text) return;
    if (emit) {
        text->next = s->batch_text;
        s->batch_text = text;
    } else db_free(s->db, text);
}

/* ORDER BY the primary key, ascending, with a full top-N set whose last
 * key precedes next_key: no later row in key order can enter the set. */
int db_top_n_settled(db_stmt_t *s, const db_value_t *next_key)
{
    const db_value_t *worst;
    db_order_t *order;
    if (s->key_order_plan <= 0 || !s->keep || !s->candidate || s->best_count != s->keep)
        return 0;
    order = (db_order_t *)ds_vec_data(&s->order);
    worst = (const db_value_t *)heap_worst(s) + order->slot;
    return db_compare_values(worst, next_key) < 0;
}

void db_close_best(db_stmt_t *s)
{
    size_t i;
    for (i = s->best_next; i < s->best_count; i++) db_free(s->db, best_text(s, s->best_heap[i]));
    db_free(s->db, s->best_pool);
    db_free(s->db, s->best_heap);
    db_free(s->db, s->best_seq);
    s->best_pool = NULL;
    s->best_heap = NULL;
    s->best_seq = NULL;
    s->best_count = s->best_room = s->best_next = 0;
    s->best_arrivals = 0;
}

/* Retain a completed result tuple in the output operator. */
static db_status_t store_result(db_stmt_t *s, db_value_t *values)
{
    if (s->keep) {
        db_text_block_t *text;
        db_status_t status;
        size_t slot;
        text = NULL;
        s->sort_stats.method = DB_SORT_TOP_N;
        s->sort_stats.input_rows++;
        if (s->best_count == s->keep) {
            if (order_keys(values, heap_worst(s), s) >= 0) return DB_OK;
        } else if (s->best_count == s->best_room) {
            status = grow_best(s);
            if (status != DB_OK) return status;
        }
        if (s->owns_heap_text) {
            status = db_hold_text(s->db, values, s->result_width, &text);
            if (status != DB_OK) return status;
            memcpy((char *)values + s->results.elem_size, &text, sizeof(text));
        }
        if (s->best_count == s->keep) {
            /* The newcomer takes the largest tuple's slot. */
            slot = s->best_heap[0];
            db_free(s->db, best_text(s, slot));
            memcpy(best_tuple(s, slot), values, s->best_bytes);
            s->best_seq[slot] = s->best_arrivals++;
            best_replace_top(s, s->best_count);
        } else {
            slot = s->best_count;
            memcpy(best_tuple(s, slot), values, s->best_bytes);
            s->best_seq[slot] = s->best_arrivals++;
            s->best_heap[s->best_count++] = slot;
            best_sift_up(s, slot);
        }
    } else if (s->sorted_distinct || ds_vec_size(&s->order)) {
        return db_sort_append(s, values);
    } else if (s->candidate) {
        /* values is never inside results: emplace and copy. */
        void *placed;
        placed = ds_vec_emplace(&s->results);
        if (!placed) return db_alloc_error(s->db);
        memcpy(placed, values, s->results.elem_size);
    }
    return DB_OK;
}

/* Phase two of a window query hands each completed output tuple here. */
static db_status_t filter_distinct(db_stmt_t *s, db_value_t *values);

db_status_t db_emit_window_row(db_stmt_t *s, db_value_t *values)
{
    db_status_t status;
    if (s->distinct && !s->sorted_distinct) {
        status = admit(s, &s->output_set, values);
        if (status != DB_ROW) return status == DB_DONE ? DB_OK : status;
    } else if (s->distinct_filtering) {
        status = filter_distinct(s, values);
        if (status != DB_ROW) return status == DB_DONE ? DB_OK : status;
    }
    return store_result(s, values);
}

static db_status_t append_result(db_stmt_t *s, const db_value_t *row)
{
    db_order_t *key;
    db_value_t *values;
    size_t i;
    db_status_t status;
    db_value_t first;
    size_t computed;
    computed = DB_NONE;
    if (s->windowed) return db_window_add(s, row);
    if (s->keep && !s->values_query && !(s->distinct && !s->sorted_distinct) && !s->distinct_filtering &&
        DB_VSIZE(&s->order) && s->best_count == s->keep) {
        /* A full top-N heap: most rows lose to its worst on the first key
         * alone, so compare that before projecting anything. */
        const db_value_t *worst;
        int cmp;
        key = (db_order_t *)DB_VDATA(&s->order);
        status = key->program ? db_eval(s, key->program, row, &first) :
                 key->slot < DB_VSIZE(&s->projections) ? project(s, key->slot, row, &first) : DB_DONE;
        if (status == DB_OK) {
            worst = (const db_value_t *)heap_worst(s) + key->slot;
            if (first.type == DB_INTEGER && worst->type == DB_INTEGER)
                cmp = first.u.basic.integer < worst->u.basic.integer ? -1 : first.u.basic.integer > worst->u.basic.integer;
            else cmp = db_compare_values(&first, worst);
            if (cmp && (first.type == DB_NULL || worst->type == DB_NULL)) cmp = key->nulls_first ? cmp : -cmp;
            else if (key->descending) cmp = -cmp;
            if (cmp > 0) {
                s->sort_stats.method = DB_SORT_TOP_N;
                s->sort_stats.input_rows++;
                return DB_OK;
            }
            /* The first distance is already a scalar, owned by value.
             * Keep it for ties and winners as well as heap comparisons. */
            if (s->distance_order) computed = key->slot;
        } else if (status != DB_DONE) return status;
    }
    values = s->candidate ? s->candidate : (db_value_t *)ds_vec_emplace(&s->results);
    if (!values) return db_alloc_error(s->db);
    if (computed != DB_NONE) {
        values[computed] = first;
        s->search_stats.score_reuses++;
    }
    if (s->values_query) status = db_eval_values_row(s, s->position, values);
    else status = project_list(s, row, values, computed);
    if (status != DB_OK) return status;
    if ((s->transient_rows || s->has_ordered || db_hybrid_grouping(s)) && s->grouped && !s->keep &&
        !s->sorted_distinct && !ds_vec_size(&s->order)) {
        status = db_hold_run_text(s, values, s->result_width);
        if (status != DB_OK) return status;
    }
    if (s->distinct && !s->sorted_distinct) {
        status = admit(s, &s->output_set, values);
        if (status != DB_ROW) return status == DB_DONE ? DB_OK : status;
    } else if (s->distinct_filtering) {
        status = filter_distinct(s, values);
        if (status != DB_ROW) return status == DB_DONE ? DB_OK : status;
    }
    for (i = 0; i < ds_vec_size(&s->order); i++) {
        key = (db_order_t *)ds_vec_at(&s->order, i);
        if (key->program && key->slot != computed) {
            status = db_eval(s, key->program, row, &values[key->slot]);
            if (status != DB_OK) return status;
        }
    }
    if (s->lock_slot) {
        /* The locked rows' ids, hidden, through the sort. */
        values[s->lock_slot] = db_row_id_value(s->left_id);
        for (i = 0; i < ds_vec_size(&s->joins); i++)
            values[s->lock_slot + 1 + i] = db_row_id_value(((db_join_t *)ds_vec_at(&s->joins, i))->current_id);
    }
    return store_result(s, values);
}

/* Equal cells hash alike, whatever their types: every map built on this
 * hash mixes it again (DSA maps do), so a cheap fold of the cells will do. */
#define TUPLE_FOLD(h, v) (((((h) ^ (v)) * 0x9E3779B1UL) + 0x7F4A7C15UL) & 0xFFFFFFFFUL)

static unsigned long tuple_hash(const void *key, void *user)
{
    const db_value_t *cells;
    size_t width, i;
    unsigned long hash, value;
    cells = (const db_value_t *)key;
    width = *(const size_t *)user;
    hash = 0;
    for (i = 0; i < width; i++) {
        if (cells[i].type == DB_INTEGER) value = DB_LONG_HASH(cells[i].u.basic.integer);
        else if (db_is_collection(cells[i].type)) value = db_collection_hash(&cells[i]);
        else if (cells[i].type == DB_RECORD) value = db_record_hash(&cells[i]);
        else if (cells[i].type == DB_JSONB) {
            /* Equal documents (1.0 and 1, members in any order) alike. */
            db_jsonb_t root;
            db_jsonb_of(&cells[i], &root);
            value = db_jsonb_hash(&root);
        }
        else if (db_is_string(cells[i].type))
            value = db_collation_tag(&cells[i]) ? db_collate_hash(db_collation_tag(&cells[i]), &cells[i]) :
                    ds_hash_fnv1a32(cells[i].u.basic.text.data, db_text_key_size(&cells[i]));
        else if (db_is_temporal(cells[i].type)) {
            const db_temporal_t *t;
            t = &cells[i].u.temporal;
            value = TUPLE_FOLD(TUPLE_FOLD((unsigned long)t->day, (unsigned long)t->second),
                               (unsigned long)t->microsecond);
        } else if (db_is_any_interval(cells[i].type))
            value = db_interval_hash(&cells[i]);
        else if (db_is_numeric(cells[i].type))
            value = db_numeric_hash(&cells[i]);
        else value = cells[i].type == DB_NULL ? DB_NULL_HASH : (unsigned long)cells[i].u.basic.integer;
        hash = TUPLE_FOLD(hash, value & 0xFFFFFFFFUL);
    }
    return hash;
}

unsigned long db_tuple_hash(const db_value_t *cells, size_t width)
{
    return tuple_hash(cells, &width);
}

static int tuple_compare(const db_value_t *a, const db_value_t *b, size_t count)
{
    size_t i;
    int cmp;
    for (i = 0; i < count; i++) {
        cmp = db_compare_values(&a[i], &b[i]);
        if (cmp) return cmp;
    }
    return 0;
}

static bool tuple_equal(const void *a, const void *b, void *user)
{
    const db_value_t *x, *y;
    size_t i, width;
    x = (const db_value_t *)a;
    y = (const db_value_t *)b;
    width = *(const size_t *)user;
    for (i = 0; i < width; i++) {
        /* INTEGERs and plain strings, the usual keys, directly; the rest
         * as db_compare_values. */
        if (x[i].type == DB_INTEGER && y[i].type == DB_INTEGER) {
            if (x[i].u.basic.integer != y[i].u.basic.integer) return false;
        } else if (x[i].type == DB_TEXT && y[i].type == DB_TEXT &&
                   !((long)(x[i].zone | y[i].zone) | x[i].u.basic.integer | y[i].u.basic.integer)) {
            size_t n;
            n = x[i].u.basic.text.size;
            if (n != y[i].u.basic.text.size ||
                (n && memcmp(x[i].u.basic.text.data, y[i].u.basic.text.data, n))) return false;
        } else if (db_compare_values(&x[i], &y[i])) return false;
    }
    return true;
}

db_status_t db_tuple_map(db_stmt_t *s, db_map_t *map, size_t *width, size_t payload, int role)
{
    return db_tuple_map_db(s->db, map, width, payload, role);
}

/* A map of tuples (width values each) with payload bytes per key, its
 * structure the role's setting (unique_map, join_map, group_map,
 * distinct_map; the engine's own maps are Swiss tables). */
db_status_t db_tuple_map_db(db_t *db, db_map_t *map, size_t *width, size_t payload, int role)
{
    long spec;
    spec = role == DB_MAP_ROLE_UNIQUE ? db->settings[DB_SETTING_UNIQUE_MAP] :
           role == DB_MAP_ROLE_JOIN ? db->settings[DB_SETTING_JOIN_MAP] :
           role == DB_MAP_ROLE_GROUP ? db->settings[DB_SETTING_GROUP_MAP] :
           role == DB_MAP_ROLE_DISTINCT ? db->settings[DB_SETTING_DISTINCT_MAP] : DB_MAP_SPEC(DB_MAP_SWISS, 0, 0, 0);
    if (db_map_init_spec(map, spec, *width * sizeof(db_value_t), payload, tuple_hash, tuple_equal, width,
                         &db->context) != DS_OK)
        return db_alloc_error(db);
    return DB_OK;
}

/* The offset is relative to the value slot and survives DSA map rehashes. */
static db_average_t *average_state(const db_aggregate_t *agg, db_value_t *slot)
{
    return (db_average_t *)((unsigned char *)slot + agg->average_offset);
}

/* APPROX_COUNT_DISTINCT's sketch over its registers beside the slot. */
static void sketch_view(const db_aggregate_t *agg, db_value_t *slot, ds_hll_t *hll)
{
    hll->registers = (unsigned char *)average_state(agg, slot);
    hll->precision = agg->precision;
    hll->count = (size_t)1 << agg->precision;
    hll->context = NULL;
    hll->fixed = true;
}

/* A value into the sketch (db_sketch_hash: equal values share it, 1 and
 * 1.0 too, as COUNT(DISTINCT) compares them). */
static void sketch_add(const db_aggregate_t *agg, db_value_t *slot, const db_value_t *value)
{
    ds_hll_t hll;
    sketch_view(agg, slot, &hll);
    ds_hll_add_hash(&hll, db_sketch_hash(value));
}

static void sketch_result(const db_aggregate_t *agg, db_value_t *slot)
{
    ds_hll_t hll;
    double estimate;
    sketch_view(agg, slot, &hll);
    estimate = ds_hll_estimate(&hll);
    db_value_clear(slot);
    slot->type = DB_INTEGER;
    slot->u.basic.integer = (long)(estimate + 0.5);
}

static db_status_t finish_averages(db_stmt_t *s, db_value_t *state)
{
    db_aggregate_t *agg;
    db_status_t status;
    size_t i;
    if (!s->has_average) return DB_OK;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (DB_SKETCH_STATE(agg->kind)) sketch_result(agg, &state[i]);
        if (agg->kind == AGG_AVG && state[i].type == DB_INTERVAL) {
            /* The sum over the count, as PostgreSQL's interval_avg. */
            (void)db_pgi_scale(s->db, &state[i], (double)average_state(agg, &state[i])->count, 1, 0, &state[i]);
            continue;
        }
        if (DB_AVERAGE_STATE(agg->kind)) {
            status = db_aggregate_result(s->db, agg->kind, average_state(agg, &state[i]), &state[i]);
            if (status != DB_OK) return status;
            /* AVG of intervals averages their months or seconds. */
            if (agg->kind == AGG_AVG && agg->argument && db_is_interval(agg->argument->type))
                db_interval_average(s->db, agg->argument->type, &state[i]);
        }
    }
    return DB_OK;
}

static void init_aggregates(db_stmt_t *s, db_value_t *state)
{
    size_t i;
    db_aggregate_t *agg;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        db_value_clear(&state[i]);
        if (DB_AVERAGE_STATE(agg->kind)) memset(average_state(agg, &state[i]), 0, DB_AVERAGE_BYTES(agg->kind));
        if (DB_SKETCH_STATE(agg->kind)) memset(average_state(agg, &state[i]), 0, (size_t)1 << agg->precision);
        if (agg->kind == AGG_COUNT || agg->kind == AGG_COUNT_IF || DB_SKETCH_STATE(agg->kind))
            state[i].type = DB_INTEGER;
    }
}

/* NULL input represents a rejected FILTER or a NULL argument. COUNT(*)
 * uses a non-NULL marker. All input text is borrowed under the read guard. */
/* The aggregate's argument for row; *included is 0 when FILTER drops it. */
static db_status_t aggregate_input(db_stmt_t *s, db_aggregate_t *agg,
                                   const db_value_t *row, db_value_t *value, int *included)
{
    db_status_t status;
    db_value_clear(value);
    *included = 0;
    if (agg->filter) {
        status = predicate(s, agg->filter, row);
        if (status == DB_DONE) return DB_OK;
        if (status != DB_ROW) return status;
    }
    *included = 1;
    if (agg->argument) return db_eval(s, agg->argument, row, value);
    value->type = DB_INTEGER;
    value->u.basic.integer = 1;
    return DB_OK;
}

static db_status_t aggregate_step(db_stmt_t *s, db_aggregate_t *agg,
                                   db_value_t *state, db_value_t value,
                                   db_value_t *keys)
{
    db_status_t status;
    if (value.type == DB_NULL) return DB_OK;
    if (agg->distinct && s->group_input != DB_GROUP_SINGLE_ROW) {
        if (s->sort_memory) return db_distinct_add(s, agg, &value);
        keys[ds_vec_size(&s->groups)] = value;
        if (db_map_contains(agg->seen, keys)) return DB_OK;
        /* Rows that do not outlast the next one (transient rows, text
         * rewound per row for hashed groups): the set keeps copies. */
        if (s->transient_rows || s->hashing_groups || s->group_cursor) {
            status = db_hold_text(s->db, keys, s->aggregate_key_width, &s->seen_text);
            if (status != DB_OK) return status;
        }
        if (db_map_insert(agg->seen, keys, NULL) != DS_OK) return db_alloc_error(s->db);
    }
    return db_fold_value(s, agg, state, value);
}

/* state += value for two DECIMALs of one scale, a digit pair at a time
 * in their own base-100 form: 0 when the sum needs more digits than a
 * DECIMAL holds (db_apply decides then). */
static int decimal_add(db_value_t *state, const db_value_t *value)
{
    db_number_t r;
    const db_number_t *a, *b, *big, *small;
    int i, carry, t;
    a = &state->u.num;
    b = &value->u.num;
    if (a->scale != b->scale) return 0;
    r = *a;
    if (a->negative == b->negative) {
        carry = 0;
        for (i = 0; i < DB_PRECISION / 2; i++) {
            t = a->pair[i] + b->pair[i] + carry;
            carry = t >= 100;
            r.pair[i] = (unsigned char)(carry ? t - 100 : t);
        }
        if (carry) return 0;
        state->u.num = r;
        return 1;
    }
    /* Opposite signs: the larger magnitude less the smaller, its sign. */
    for (i = DB_PRECISION / 2 - 1; i >= 0 && a->pair[i] == b->pair[i]; i--) {}
    if (i < 0) {
        memset(&r, 0, sizeof(r));
        r.scale = a->scale;
        state->u.num = r;
        return 1;
    }
    big = a->pair[i] > b->pair[i] ? a : b;
    small = big == a ? b : a;
    carry = 0;
    for (i = 0; i < DB_PRECISION / 2; i++) {
        t = big->pair[i] - small->pair[i] - carry;
        carry = t < 0;
        r.pair[i] = (unsigned char)(carry ? t + 100 : t);
    }
    r.negative = big->negative;
    r.scale = a->scale;
    state->u.num = r;
    return 1;
}

/* Adds v to a count, or to a sum of INTEGERs: an INTEGER while it stays
 * in range, then the BIGINT that COUNT and SUM of INTEGERs are (value.c).
 * A NULL state starts at 0. */
db_status_t db_count_add(db_t *db, db_value_t *state, long v)
{
    db_value_t x, sum;
    db_status_t status;
    if (state->type == DB_NULL) {
        db_value_clear(state);
        state->type = DB_INTEGER;
    }
    if (state->type == DB_INTEGER && v >= DB_INTEGER_MIN && v <= DB_INTEGER_MAX &&
        !(v > 0 && state->u.basic.integer > DB_INTEGER_MAX - v) &&
        !(v < 0 && state->u.basic.integer < DB_INTEGER_MIN - v)) {
        state->u.basic.integer += v;
        return DB_OK;
    }
    if (state->type == DB_INTEGER) db_widen(state, DB_BIGINT);
    db_value_clear(&x);
    x.type = DB_INTEGER;
    x.u.basic.integer = v;
    if (v < DB_INTEGER_MIN || v > DB_INTEGER_MAX) db_widen(&x, DB_BIGINT);
    status = db_apply(db, OP_ADD, state, &x, 0, &sum);
    if (status == DB_OK) *state = sum;
    return status;
}

db_status_t db_fold_value(db_stmt_t *s, db_aggregate_t *agg, db_value_t *state, db_value_t value)
{
    db_value_t sum;
    db_status_t status;
    int cmp;
    /* A SUM of BIGINTs is a DECIMAL (db_aggregate_type), the digits alike. */
    if (agg->kind == AGG_SUM && value.type == DB_BIGINT) value.type = DB_DECIMAL;
    /* SUM of INTEGERs that stays in range: the common case, directly. */
    if (agg->kind == AGG_SUM && value.type == DB_INTEGER && state->type == DB_INTEGER &&
        !(value.u.basic.integer > 0 && state->u.basic.integer > DB_INTEGER_MAX - value.u.basic.integer) &&
        !(value.u.basic.integer < 0 && state->u.basic.integer < DB_INTEGER_MIN - value.u.basic.integer)) {
        state->u.basic.integer += value.u.basic.integer;
        return DB_OK;
    }
    /* So are MIN and MAX of INTEGERs, as the comparison below decides. */
    if ((agg->kind == AGG_MIN || agg->kind == AGG_MAX) && value.type == DB_INTEGER &&
        (state->type == DB_INTEGER || state->type == DB_NULL)) {
        if (state->type == DB_NULL ||
            (agg->kind == AGG_MIN ? value.u.basic.integer < state->u.basic.integer :
                                    value.u.basic.integer > state->u.basic.integer)) *state = value;
        return DB_OK;
    }
    if (DB_SKETCH_STATE(agg->kind)) {
        sketch_add(agg, state, &value);
        return DB_OK;
    }
    if (agg->kind == AGG_AVG && value.type == DB_INTERVAL) {
        /* PostgreSQL's interval: the sum in the slot, the count beside. */
        db_average_t *avg;
        avg = average_state(agg, state);
        if (avg->count == DB_INTEGER_MAX) return db_fail(s->db, DB_RANGE, 0, "AVG input count exceeds INTEGER range");
        status = state->type == DB_NULL ? db_pgi_from(s->db, &value, 0, state) :
                                          db_pgi_add(s->db, state, &value, 0, 0, state);
        if (status == DB_OK) avg->count++;
        return status;
    }
    if (agg->kind == AGG_AVG)
        return db_average_add(s->db, average_state(agg, state), &value, agg->distinct);
    if (DB_PAIR_AGGREGATE(agg->kind))
        return db_covariance_add(s->db, average_state(agg, state), &value);
    if (DB_AVERAGE_STATE(agg->kind))
        return db_variance_add(s->db, average_state(agg, state), &value);
    if (agg->kind == AGG_COUNT || agg->kind == AGG_COUNT_IF) {
        if (agg->kind == AGG_COUNT_IF && !value.u.basic.integer) return DB_OK;
        if (state->type == DB_INTEGER && state->u.basic.integer != DB_INTEGER_MAX) state->u.basic.integer++;
        else return db_count_add(s->db, state, 1);
    } else if ((s->group_cursor || s->hashing_groups || (s->transient_rows && !s->hash_view)) &&
               db_is_string(value.type)) {
        char *copy;
        cmp = db_compare_values(&value, state);
        if (state->type == DB_NULL || (agg->kind == AGG_MIN ? cmp < 0 : cmp > 0)) {
            copy = db_copy(s->db, value.u.basic.text.data, value.u.basic.text.size);
            if (!copy) return db_alloc_error(s->db);
            db_value_release(s->db, state);
            *state = value;
            state->u.basic.text.data = copy;
        }
    } else if (state->type == DB_NULL) *state = value;
    else if (agg->kind >= AGG_BIT_AND && agg->kind <= AGG_BIT_XOR) {
        db_op_t op;
        op = agg->kind == AGG_BIT_AND ? OP_BITAND : agg->kind == AGG_BIT_OR ? OP_BITOR : OP_BITXOR;
        db_bitwise(op, state, &value, state);
    } else if (agg->kind == AGG_SUM) {
        if (state->type == DB_DECIMAL && value.type == DB_DECIMAL && decimal_add(state, &value)) return DB_OK;
        /* A sum of INTEGERs past their range goes on as the BIGINT it is. */
        if (state->type == DB_INTEGER) db_widen(state, DB_BIGINT);
        status = db_apply(s->db, OP_ADD, state, &value, 0, &sum);
        if (status != DB_OK) return status;
        *state = sum;
    } else {
        cmp = db_compare_values(&value, state);
        if (((agg->kind == AGG_MIN || agg->kind == AGG_EVERY) && cmp < 0) ||
            ((agg->kind == AGG_MAX || agg->kind == AGG_BOOL_OR) && cmp > 0) ||
            /* Of equal intervals ('1 mon', '30 days') the later, as PostgreSQL's. */
            (!cmp && value.type == DB_INTERVAL && (agg->kind == AGG_MIN || agg->kind == AGG_MAX)))
            *state = value;
    }
    return DB_OK;
}

enum { AGG_FAST_NONE = 1, AGG_FAST_COUNT_ROWS, AGG_FAST_COUNT, AGG_FAST_MIN, AGG_FAST_MAX, AGG_FAST_SUM };

/* COUNT(*), or COUNT, MIN, MAX or SUM of an INTEGER column, plainly. */
static void aggregate_shape(db_aggregate_t *agg)
{
    const db_instruction_t *ins;
    agg->fast = AGG_FAST_NONE;
    if (agg->filter || agg->ordered || agg->distinct) return;
    if (!agg->argument) {
        if (agg->kind == AGG_COUNT) agg->fast = AGG_FAST_COUNT_ROWS;
        return;
    }
    ins = (const db_instruction_t *)DB_VDATA(&agg->argument->code);
    if (DB_VSIZE(&agg->argument->code) != 1 || ins->op != OP_COLUMN || ins->result_type != DB_INTEGER) return;
    agg->fast_column = ins->index;
    switch (agg->kind) {
    case AGG_COUNT: agg->fast = AGG_FAST_COUNT; break;
    case AGG_MIN: agg->fast = AGG_FAST_MIN; break;
    case AGG_MAX: agg->fast = AGG_FAST_MAX; break;
    case AGG_SUM: agg->fast = AGG_FAST_SUM; break;
    default: break;
    }
}

static db_status_t accumulate(db_stmt_t *s, db_value_t *state, const db_value_t *row,
                              db_value_t *keys)
{
    size_t i;
    db_aggregate_t *agg;
    db_value_t value;
    db_status_t status;
    for (i = 0; i < DB_VSIZE(&s->aggregates); i++) {
        int included;
        agg = (db_aggregate_t *)DB_VDATA(&s->aggregates) + i;
        if (!agg->fast) aggregate_shape(agg);
        if (agg->fast == AGG_FAST_COUNT_ROWS) {
            if (state[i].type == DB_INTEGER && state[i].u.basic.integer != DB_INTEGER_MAX) {
                state[i].u.basic.integer++;
                continue;
            }
        } else if (agg->fast != AGG_FAST_NONE) {
            /* As db_fold_value folds INTEGERs, while COUNT and SUM stay in
             * range; NULLs are skipped. */
            const db_value_t *x;
            db_value_t *st;
            long v, w;
            x = row + agg->fast_column;
            st = &state[i];
            if (x->type == DB_NULL) continue;
            if (x->type == DB_INTEGER && (st->type == DB_INTEGER || st->type == DB_NULL)) {
                v = x->u.basic.integer;
                w = st->u.basic.integer;
                if (agg->fast == AGG_FAST_MIN) {
                    if (st->type == DB_NULL || v < w) *st = *x;
                    continue;
                }
                if (agg->fast == AGG_FAST_MAX) {
                    if (st->type == DB_NULL || v > w) *st = *x;
                    continue;
                }
                if (agg->fast == AGG_FAST_COUNT) {
                    if (w != DB_INTEGER_MAX) {
                        st->u.basic.integer = w + 1;
                        continue;
                    }
                } else if (st->type == DB_NULL) {
                    *st = *x;
                    continue;
                } else if (!(v > 0 && w > DB_INTEGER_MAX - v) && !(v < 0 && w < DB_INTEGER_MIN - v)) {
                    st->u.basic.integer = w + v;
                    continue;
                }
            }
        }
        if (!agg->filter && !agg->ordered && !agg->distinct && agg->argument) {
            /* The plain aggregate of an argument: fold its non-NULL values. */
            status = db_eval(s, agg->argument, row, &value);
            if (status != DB_OK) return status;
            if (value.type == DB_NULL) continue;
            if (agg->kind == AGG_COUNT && state[i].type == DB_INTEGER && state[i].u.basic.integer != DB_INTEGER_MAX) {
                state[i].u.basic.integer++;
                continue;
            }
            status = db_fold_value(s, agg, &state[i], value);
            if (status != DB_OK) return status;
            continue;
        }
        status = aggregate_input(s, agg, row, &value, &included);
        if (status == DB_OK && agg->ordered) {
            db_value_t inputs[DB_MAX_COLUMNS + 1];
            if (value.type != DB_NULL ||
                (included && (agg->kind == AGG_ARRAY_AGG || DB_DOCUMENT_ARRAY_AGG(agg->kind)))) {
                status = db_ordered_inputs(s, agg, row, inputs);
                if (status == DB_OK) status = db_ordered_add(s, agg, &value, inputs);
            }
        } else if (status == DB_OK) status = aggregate_step(s, agg, &state[i], value, keys);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t finish_group(db_stmt_t *s, const db_value_t *row, db_value_t *state)
{
    db_status_t status;
    status = finish_averages(s, state);
    if (status != DB_OK) return status;
    s->aggregate_values = state;
    status = predicate(s, s->having_predicate, row);
    if (status == DB_ROW) status = append_result(s, row);
    else if (status == DB_DONE) status = DB_OK;
    s->aggregate_values = NULL;
    return status;
}

static int table_edge_id(db_table_t *table, int last, unsigned long *id)
{
    size_t i, n;
    db_row_slot_t *slot;
    if (table->disk) return db_disk_edge_id(table, last, id);
    n = ds_vec_size(&table->rows);
    *id = 0;
    if (table->holes == n) return 1;
    for (i = 0; i < n; i++) {
        slot = db_slot(table, last ? n-1-i : i);
        if (slot->stored) { *id = slot->id; break; }
    }
    return 1;
}

/* Return DB_DONE when an expression requires the regular aggregate path. */
static db_status_t metadata_group(db_stmt_t *s, db_value_t *state)
{
    size_t i, count, value;
    db_aggregate_t *agg;
    db_instruction_t *ins;
    db_column_t *column;
    unsigned long id;
    int last, have_edge[2], whole;
    db_value_t edge[2];
    db_status_t status;
    have_edge[0] = have_edge[1] = 0;
    /* Every row, or exactly the probed ones: else only index edges. */
    whole = !s->predicate || s->probe_exact;
    if (s->probe_exact) count = s->probe_count;
    else count = s->table->disk ? db_disk_count(s->table) :
                 ds_vec_size(&s->table->rows) - s->table->holes;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (agg->filter) return DB_DONE;
        /* Index edges last, once every other aggregate is answered. */
        if ((agg->kind == AGG_MIN || agg->kind == AGG_MAX) && agg->edge_index) continue;
        if (!whole) return DB_DONE;
        ins = NULL;
        if (agg->argument) {
            if (ds_vec_size(&agg->argument->code) != 1) return DB_DONE;
            ins = (db_instruction_t *)ds_vec_data(&agg->argument->code);
        }
        if (agg->kind == AGG_COUNT) {
            value = count;
            if (ins && ins->op == OP_LITERAL) {
                if (ins->value.type == DB_NULL) value = 0;
                else if (agg->distinct && count) value = 1;
            } else if (ins && ins->op == OP_COLUMN) {
                column = (db_column_t *)ds_vec_at(&s->table->columns, ins->index);
                if (!column->primary && (!column->not_null || agg->distinct)) return DB_DONE;
            } else if (ins && ins->op != OP_ROW_ID) return DB_DONE;
            db_value_clear(&state[i]);
            state[i].type = DB_INTEGER;
            status = db_count_add(s->db, &state[i], (long)value);
            if (status != DB_OK) return status;
        } else if ((agg->kind == AGG_MIN || agg->kind == AGG_MAX) &&
                   ins && ins->op == OP_ROW_ID) {
            if (s->probe_exact)
                id = count ? db_slot(s->table, s->probe_slots[agg->kind == AGG_MAX ? count-1 : 0])->id : 0;
            else if (!table_edge_id(s->table, agg->kind == AGG_MAX, &id)) return DB_DONE;
            state[i] = db_row_id_value(id);
        } else if ((agg->kind == AGG_MIN || agg->kind == AGG_MAX) && s->table->disk &&
                   ins && ins->op == OP_COLUMN && ins->index == s->table->primary) {
            last = agg->kind == AGG_MAX;
            if (!have_edge[last]) {
                status = db_disk_key_extreme(s, last, &edge[last]);
                if (status != DB_OK) return status;
                have_edge[last] = 1;
            }
            state[i] = edge[last];
        } else return DB_DONE;
    }
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if ((agg->kind != AGG_MIN && agg->kind != AGG_MAX) || !agg->edge_index) continue;
        status = db_index_extreme(s, agg->edge_index, agg->kind == AGG_MAX, &state[i]);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t global_group(db_stmt_t *s)
{
    const db_value_t *row;
    db_value_t *state, keys[DB_MAX_COLUMNS + 1];
    db_status_t status;
    state = (db_value_t *)db_calloc(s->db, 1, s->aggregate_state_bytes);
    if (!state) return db_alloc_error(s->db);
    init_aggregates(s, state);
    /* A probe that reads every row this run (scan_fallback: a DOUBLE key
     * several integer keys round to) counts nothing from its slots: the
     * rows come through source_next, the WHERE deciding. */
    if (!s->series && s->table && (!s->predicate || s->probe_exact || s->range_index_decides) &&
        !ds_vec_size(&s->joins) && !s->scan_fallback) {
        status = metadata_group(s, state);
        if (status != DB_DONE) {
            if (status == DB_OK) status = finish_group(s, s->null_keys, state);
            db_free(s->db, state);
            return status;
        }
        init_aggregates(s, state);
    }
    /* Aggregates of INTEGER columns over one table: the column mirror. A
     * key range of more than a 32nd of the rows reads it too while it is
     * current: a column at a time, every row costs less than a 32nd of a
     * row read by key (bench/server_profile.py's ranges, a 20th of the
     * table: 0.6 ms against 1.0). A stale one is not built again for it:
     * under writes the range reads the rows it names. */
    s->db->mirror_pins++;
    if (s->range_active && s->probe_count > ds_vec_size(&s->table->rows) / 32 && db_columnar_current(s->table)) {
        s->range_active = 0;
        status = db_columnar_aggregate(s, state);
        s->range_active = 1;
        if (status == DB_DONE) init_aggregates(s, state);
    } else status = db_columnar_aggregate(s, state);
    s->db->mirror_pins--;
    if (status != DB_DONE) {
        if (status == DB_OK && s->profile) db_profile_column_mirror(s);
        if (status == DB_OK) status = finish_group(s, s->null_keys, state);
        db_free(s->db, state);
        return status;
    }
    init_aggregates(s, state);
    /* One INTEGER aggregate over one table reads the candidate rows
     * directly: resident slots as left_next chooses them, or page rows; a
     * WHERE runs through db_test as it would in source_next. */
    if (!s->series && s->table && !ds_vec_size(&s->joins) && ds_vec_size(&s->aggregates) == 1 &&
        !(s->table->disk && s->count_blocks) && !s->scan_fallback) {
        db_aggregate_t *agg;
        db_instruction_t *ins;
        agg = (db_aggregate_t *)ds_vec_data(&s->aggregates);
        ins = agg->argument && ds_vec_size(&agg->argument->code) == 1 ?
              (db_instruction_t *)ds_vec_data(&agg->argument->code) : NULL;
        if (!agg->filter && !agg->distinct && !agg->ordered && agg->argument && !ins &&
            agg->argument->type == DB_INTEGER && !s->transient_rows && !s->group_cursor &&
            (agg->kind == AGG_SUM || agg->kind == AGG_MIN || agg->kind == AGG_MAX || agg->kind == AGG_COUNT ||
             agg->kind == AGG_AVG)) {
            /* An INTEGER expression: the same rows, its value folded as
             * accumulate folds it, without the row-by-row operator calls. */
            db_row_slot_t *slots;
            db_table_t *input;
            db_value_t value;
            size_t i, first, total, pos;
            int probed, paged;
            input = s->left_copy && s->range_active ? s->left_copy : s->table;
            paged = input->disk != NULL;
            slots = (db_row_slot_t *)ds_vec_data(&input->rows);
            first = 0;
            total = paged ? DB_NONE : ds_vec_size(&input->rows);
            probed = s->probe_list || s->range_active;
            if (paged) ;
            else if (probed) total = s->probe_count;
            else if (s->lookup) total = s->point_row == DB_NONE ? 0 : 1;
            else if (s->lower_id || s->upper_id) {
                first = s->scan_first;
                total = s->scan_end - first;
            }
            status = DB_OK;
            for (pos = 0; pos < total; pos++) {
                if (paged) {
                    status = db_disk_next(s, &row);
                    if (status != DB_ROW) {
                        if (status == DB_DONE) status = DB_OK;
                        break;
                    }
                    status = DB_OK;
                } else {
                    if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
                    i = probed ? s->probe_slots[pos] : s->lookup ? s->point_row : first + pos;
                    row = db_row_peek(s->db, input, &slots[i], &s->held);
                    if (!row) continue;
                    s->left_id = slots[i].id;
                }
                if (s->predicate && !s->probe_exact && !(s->range_active && s->range_decides && !s->pushed_active)) {
                    status = db_test(s, s->predicate, row);
                    if (status == DB_DONE) { status = DB_OK; continue; }
                    if (status != DB_ROW) break;
                    status = DB_OK;
                }
                status = db_eval(s, agg->argument, row, &value);
                if (status != DB_OK) break;
                if (value.type == DB_NULL) continue;
                if (agg->kind == AGG_COUNT && state->type == DB_INTEGER && state->u.basic.integer != DB_INTEGER_MAX) {
                    state->u.basic.integer++;
                    continue;
                }
                if (agg->kind == AGG_SUM && value.type == DB_INTEGER && state->type == DB_INTEGER &&
                    !(value.u.basic.integer > 0 && state->u.basic.integer > DB_INTEGER_MAX - value.u.basic.integer) &&
                    !(value.u.basic.integer < 0 && state->u.basic.integer < DB_INTEGER_MIN - value.u.basic.integer)) {
                    state->u.basic.integer += value.u.basic.integer;
                    continue;
                }
                status = db_fold_value(s, agg, state, value);
                if (status != DB_OK) break;
            }
            if (status == DB_OK) status = finish_group(s, s->null_keys, state);
            db_free(s->db, state);
            return status;
        }
        if (!agg->filter && !agg->distinct &&
            (ins ? ins->op == OP_COLUMN && ins->result_type == DB_INTEGER &&
                   (agg->kind == AGG_SUM || agg->kind == AGG_MIN || agg->kind == AGG_MAX ||
                    agg->kind == AGG_COUNT)
                 : !agg->argument && agg->kind == AGG_COUNT)) {
            db_row_slot_t *slots;
            db_table_t *input;
            size_t i, first, total, pos;
            long sum, v;
            db_value_t wide;
            int present, probed, paged, decided;
            const unsigned char *marks;
            /* An automatic index over a paged table addresses its copy. */
            input = s->left_copy && s->range_active ? s->left_copy : s->table;
            paged = input->disk != NULL;
            slots = (db_row_slot_t *)ds_vec_data(&input->rows);
            first = 0;
            total = paged ? DB_NONE : ds_vec_size(&input->rows);
            probed = s->probe_list || s->range_active;
            if (paged) ;
            else if (probed) total = s->probe_count;
            else if (s->lookup) total = s->point_row == DB_NONE ? 0 : 1;
            else if (s->lower_id || s->upper_id) {
                first = s->scan_first;
                total = s->scan_end - first;
            }
            sum = 0;
            db_value_clear(&wide);
            present = agg->kind == AGG_COUNT;
            status = DB_OK;
            marks = NULL;
            if (!paged && !probed && !s->lookup && !first && s->predicate && !s->probe_exact &&
                total == ds_vec_size(&input->rows) && db_parallel_scan(s, input, slots, total))
                marks = s->parallel_marks;
            if (!paged && !probed && !s->lookup && !ins) {
                /* COUNT(*) over a slot range: a test per row and nothing else. */
                db_program_t *test;
                db_leading_t lead;
                size_t end;
                int leading;
                test = s->predicate && !s->probe_exact ? s->predicate : NULL;
                end = first + total;
                leading = test && db_test_leading(s, test, &lead);
                if (test && !(leading && lead.decides) && !first && end == ds_vec_size(&input->rows) &&
                    db_parallel_scan(s, input, slots, end)) {
                    /* Marks the worker threads made (parallel.c). */
                    const unsigned char *marks;
                    marks = s->parallel_marks;
                    for (i = 0; i < end; i++) {
                        if (!marks[i]) continue;
                        if (marks[i] == 2) {
                            if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
                            s->left_id = slots[i].id;
                            status = db_test(s, test, db_row_peek(s->db, input, &slots[i], &s->held));
                            if (status != DB_ROW) {
                                if (status != DB_DONE) break;
                                status = DB_OK;
                                continue;
                            }
                            status = DB_OK;
                        }
                        sum++;
                    }
                    end = 0;
                } else if (leading) {
                    /* column op constant: rows it rejects cost a compare. */
                    i = first;
                    while (i < end) {
                        size_t stop;
                        if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
                        stop = end - i > 4096 ? i + 4096 : end;
                        i = leading_next(&lead, slots, i, stop);
                        if (i == stop) continue;
                        row = db_row_peek(s->db, input, &slots[i], &s->held);
                        if (db_row_is_handle(slots[i].stored)) {
                            int passes;
                            passes = leading_row(&lead, row);
                            if (!passes || (passes > 0 && lead.decides)) {
                                sum += passes > 0;
                                i++;
                                continue;
                            }
                        } else if (lead.decides && row[lead.column].type == DB_INTEGER) {
                            sum++;
                            i++;
                            continue;
                        }
                        s->left_id = slots[i++].id;
                        status = db_test(s, test, row);
                        if (status == DB_ROW) sum++;
                        else if (status != DB_DONE) break;
                        status = DB_OK;
                    }
                    end = 0;
                }
                for (i = first; i < end; i++) {
                    if (!(i & 255) && DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
                    if (!slots[i].stored) continue;
                    if (test) {
                        /* COUNT(*) alone reads no evicted row (evict.c). */
                        row = db_row_peek(s->db, input, &slots[i], &s->held);
                        s->left_id = slots[i].id;
                        status = db_test(s, test, row);
                        if (status != DB_ROW) {
                            if (status != DB_DONE) break;
                            status = DB_OK;
                            continue;
                        }
                        status = DB_OK;
                    }
                    sum++;
                }
                total = 0;
            }
            for (pos = 0; pos < total; pos++) {
                decided = 0;
                if (paged) {
                    status = db_disk_next(s, &row);
                    if (status != DB_ROW) {
                        if (status == DB_DONE) status = DB_OK;
                        break;
                    }
                    status = DB_OK;
                } else {
                    if (!(pos & 255) && DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
                    i = probed ? s->probe_slots[pos] : s->lookup ? s->point_row : first + pos;
                    if (marks && !marks[i]) continue;
                    row = db_row_peek(s->db, input, &slots[i], &s->held);
                    if (!row) continue;
                    s->left_id = slots[i].id;
                    decided = marks && marks[i] == 1;
                }
                if (s->predicate && !s->probe_exact && !decided) {
                    status = db_test(s, s->predicate, row);
                    if (status == DB_DONE) { status = DB_OK; continue; }
                    if (status != DB_ROW) break;
                    status = DB_OK;
                }
                if (ins && row[ins->index].type == DB_NULL) continue;
                v = ins ? row[ins->index].u.basic.integer : 1;
                if (agg->kind == AGG_COUNT || agg->kind == AGG_SUM) {
                    if (agg->kind == AGG_COUNT) v = 1;
                    if ((v > 0 && sum > DB_INTEGER_MAX-v) ||
                        (v < 0 && sum < DB_INTEGER_MIN-v)) {
                        /* Past INTEGER's range: the sum so far goes on in
                         * wide, as the BIGINT it is. */
                        status = db_count_add(s->db, &wide, sum);
                        if (status != DB_OK) break;
                        sum = 0;
                    }
                    sum += v;
                } else if (!present || (agg->kind == AGG_MIN ? v < sum : v > sum)) sum = v;
                present = 1;
            }
            /* Rows a page path counted without reading them (a text
             * search's postings, db_disk_seek_text). */
            if (status == DB_OK && agg->kind == AGG_COUNT && s->covered_count) {
                if (wide.type == DB_NULL && sum <= DB_INTEGER_MAX - (long)s->covered_count)
                    sum += (long)s->covered_count;
                else {
                    if (wide.type == DB_NULL) {
                        wide.type = DB_INTEGER;
                        wide.u.basic.integer = 0;
                    }
                    status = db_count_add(s->db, &wide, (long)s->covered_count);
                }
            }
            if (present && wide.type != DB_NULL) {
                if (status == DB_OK) status = db_count_add(s->db, &wide, sum);
                *state = wide;
            } else if (present) { state->type = DB_INTEGER; state->u.basic.integer = sum; }
            if (status == DB_OK) status = finish_group(s,s->null_keys,state);
            db_free(s->db,state);
            return status;
        }
    }
    /* DISTINCT aggregates append their value after the (NULL) group keys. */
    memset(keys, 0, (ds_vec_size(&s->groups) + 1) * sizeof(keys[0]));
    if (!s->compound && s->table && !s->table->disk && !s->key_cursor && !s->series && !s->probe_list &&
        !s->range_active && !s->lookup && !s->lower_id && !s->upper_id && s->id_order >= 0 &&
        !s->joined_row && !s->group_cursor && !s->hashing_groups && !s->transient_rows && !s->hash_view) {
        /* A whole resident table in slot order, as left_next and
         * source_next would deliver it, without a call per row. */
        const db_row_slot_t *slots;
        db_table_t *input;
        size_t total;
        input = s->left_copy ? s->left_copy : s->table;
        slots = (const db_row_slot_t *)DB_VDATA(&input->rows);
        total = DB_VSIZE(&input->rows);
        status = DB_DONE;
        if (!s->leading_state)
            s->leading_state = s->predicate && !s->profile && db_test_leading(s, s->predicate, &s->lead) ? 1 : 2;
        /* Worker threads' marks (parallel.c) stand in for a leading test
         * that does not decide alone. */
        if (!s->position && s->predicate && !(s->leading_state == 1 && s->lead.decides) &&
            db_parallel_scan(s, input, slots, total))
            s->leading_state = 2;
        while (s->position < total) {
            const db_row_slot_t *slot;
            if (s->leading_state == 1) {
                /* Rows the WHERE's leading comparison rejects, unread. */
                size_t stop, at;
                if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
                stop = total - s->position > 4096 ? s->position + 4096 : total;
                at = leading_next(&s->lead, slots, s->position, stop);
                s->position = at;
                if (at == stop) continue;
                slot = &slots[s->position++];
                row = db_row_peek(s->db, input, slot, &s->held);
                s->left_id = slot->id;
                if (db_row_is_handle(slot->stored)) {
                    int passes;
                    passes = leading_row(&s->lead, row);
                    if (!passes) continue;
                    if (passes < 0 || !s->lead.decides) {
                        status = db_test(s, s->predicate, row);
                        if (status == DB_DONE) continue;
                        if (status != DB_ROW) break;
                    }
                } else if (!s->lead.decides || row[s->lead.column].type != DB_INTEGER) {
                    status = db_test(s, s->predicate, row);
                    if (status == DB_DONE) continue;
                    if (status != DB_ROW) break;
                }
            } else {
                if (!(s->position & 255) && DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
                slot = &slots[s->position++];
                if (!slot->stored) continue;
                row = db_row_peek(s->db, input, slot, &s->held);
                s->left_id = slot->id;
                if (s->predicate) {
                    /* Marks decided by worker threads (parallel.c), in order. */
                    if (s->parallel_marks && s->parallel_marks[s->position - 1] != 2 &&
                        db_parallel_valid(s, input, slots, total)) {
                        if (!s->parallel_marks[s->position - 1]) continue;
                    } else {
                        status = db_test(s, s->predicate, row);
                        if (status == DB_DONE) continue;
                        if (status != DB_ROW) break;
                    }
                }
            }
            status = accumulate(s, state, row, keys);
            if (status != DB_OK) break;
            status = DB_DONE;
        }
    } else
        while ((status = source_next(s, &row)) == DB_ROW) {
            status = accumulate(s, state, row, keys);
            if (status != DB_OK) break;
        }
    if (status == DB_DONE) {
        status = db_distinct_finish(s, state);
        if (status == DB_OK) status = db_ordered_finish(s, state);
        if (status == DB_OK && s->covered_count) {
            size_t i;
            for (i = 0; i < ds_vec_size(&s->aggregates) && status == DB_OK; i++)
                status = db_count_add(s->db, &state[i], (long)s->covered_count);
        }
        if (status == DB_OK) status = finish_group(s, s->null_keys, state);
    }
    {
        size_t i;
        /* Ordered results are owned; the output holds its own copies. */
        for (i = 0; s->has_ordered && i < ds_vec_size(&s->aggregates); i++)
            if (((db_aggregate_t *)ds_vec_at(&s->aggregates, i))->ordered) db_value_release(s->db, &state[i]);
    }
    if (s->transient_rows && !s->hash_view) {
        size_t i;
        for (i = 0; i < ds_vec_size(&s->aggregates); i++) db_value_release(s->db, &state[i]);
    }
    db_free(s->db, state);
    return status;
}

static db_status_t group_value(db_stmt_t *s, const db_group_key_t *key, const db_value_t *row,
                               db_value_t *out)
{
    if (key->nulled) { db_value_clear(out); return DB_OK; }
    return db_eval(s, key->program, row, out);
}

/* AVG's state from the INTEGER total and count of its inputs, as adding
 * them one at a time leaves it: the decimal sum is exact. */
db_status_t db_average_total(db_stmt_t *s, db_aggregate_t *agg, db_value_t *state, long total, unsigned long count)
{
    db_value_t v;
    db_average_t *avg;
    db_status_t status;
    if (!count) return DB_OK;
    db_value_clear(&v);
    v.type = DB_INTEGER;
    v.u.basic.integer = total;
    avg = average_state(agg, state);
    status = db_average_add(s->db, avg, &v, 0);
    if (status == DB_OK) avg->count += count - 1;
    return status;
}

/* The same for an exact total (a DECIMAL), as folding its values one at a
 * time would leave the state: the digits' sum is exact either way. */
db_status_t db_average_total_value(db_stmt_t *s, db_aggregate_t *agg, db_value_t *state, const db_value_t *total,
                                   unsigned long count)
{
    db_average_t *avg;
    db_status_t status;
    if (!count) return DB_OK;
    avg = average_state(agg, state);
    status = db_average_add(s->db, avg, total, 0);
    if (status == DB_OK) avg->count += count - 1;
    return status;
}

/* GROUP BY one INTEGER column, or such a column modulo a constant, of one
 * resident table, with COUNT, SUM, MIN, MAX and AVG of INTEGER columns
 * (no FILTER, DISTINCT or ORDER BY): the groups folded from the column
 * mirror's arrays, an aggregate at a time. Entries are laid out as
 * int_groups lays them out (the key cell first, the states at offset,
 * stride bytes apart), in the order the groups first appear, as the row
 * path makes them; fewer than `most` groups; DATE keys too when `dates`
 * has 1, strings when it has 2 (their bytes the mirror's: the caller
 * copies them). DB_DONE when the query is not
 * one this answers, or when a SUM leaves the INTEGER range (the row path
 * then folds it as it does). */
#define COLUMNAR_GROUPS 65536
/* The aggregates' states of `count` entries from the mirror's columns,
 * each row into its entry (row_group: entry + 1, 0 for a row the WHERE
 * drops), as the row path folds them. On an error the states are
 * released and the entries freed. */
static db_status_t columnar_states(db_stmt_t *s, const unsigned int *row_group, size_t n, size_t count,
                                   unsigned char *entries, size_t stride, size_t offset)
{
    const long *values;
    const unsigned char *valid;
    unsigned char *has;
    long *acc;
    unsigned long *tally;
    size_t i, a, aggregates;
    db_status_t status;
    aggregates = ds_vec_size(&s->aggregates);
    acc = (long *)db_alloc(s->db, (count + 1) * sizeof(long));
    tally = (unsigned long *)db_alloc(s->db, (count + 1) * sizeof(unsigned long));
    has = (unsigned char *)db_alloc(s->db, count + 1);
    if (!acc || !tally || !has) {
        db_free(s->db, acc);
        db_free(s->db, tally);
        db_free(s->db, has);
        db_free(s->db, entries);
        db_clear_error(s->db);
        return DB_DONE;
    }
    for (i = 0; i < count; i++) init_aggregates(s, (db_value_t *)(entries + i * stride + offset));
    /* An aggregate at a time, into arrays by entry + 1 (0 takes the rows
     * the WHERE drops), then into the states. */
    status = DB_OK;
    for (a = 0; a < aggregates && status == DB_OK; a++) {
        db_aggregate_t *agg;
        size_t e;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, a);
        values = NULL;
        valid = NULL;
        if (agg->argument)
            db_columnar_column(s, ((const db_instruction_t *)ds_vec_data(&agg->argument->code))->index, &values,
                               &valid);
        memset(tally, 0, (count + 1) * sizeof(unsigned long));
        memset(acc, 0, (count + 1) * sizeof(long));
        memset(has, 0, count + 1);
        if (agg->kind == AGG_COUNT && !valid) {
            for (i = 0; i < n; i++) tally[row_group[i]]++;
        } else if (agg->kind == AGG_COUNT) {
            for (i = 0; i < n; i++) tally[row_group[i]] += valid[i];
        } else if (agg->kind == AGG_AVG) {
            /* NULLs are mirrored as 0: they add nothing. */
            for (i = 0; i < n; i++) {
                acc[row_group[i]] += values[i];
                tally[row_group[i]] += valid[i];
            }
        } else if (agg->kind == AGG_SUM) {
            for (i = 0; i < n; i++) {
                long v, w;
                e = row_group[i];
                if (!e || !valid[i]) continue;
                v = values[i];
                w = acc[e];
                if (has[e] && ((v > 0 && w > DB_INTEGER_MAX - v) || (v < 0 && w < DB_INTEGER_MIN - v))) {
                    status = DB_DONE;
                    break;
                }
                acc[e] = w + v;
                has[e] = 1;
            }
        } else {
            int max;
            max = agg->kind == AGG_MAX;
            for (i = 0; i < n; i++) {
                long v;
                e = row_group[i];
                if (!e || !valid[i]) continue;
                v = values[i];
                if (!has[e] || (max ? v > acc[e] : v < acc[e])) {
                    acc[e] = v;
                    has[e] = 1;
                }
            }
        }
        for (e = 1; e <= count && status == DB_OK; e++) {
            db_value_t *st;
            st = (db_value_t *)(entries + (e - 1) * stride + offset) + a;
            if (agg->kind == AGG_COUNT) {
                db_value_clear(st);
                st->type = DB_INTEGER;
                status = db_count_add(s->db, st, (long)tally[e]);
            }
            else if (agg->kind == AGG_AVG) status = db_average_total(s, agg, st, acc[e], tally[e]);
            else if (has[e])
                db_columnar_decode_column(s, ((const db_instruction_t *)ds_vec_data(&agg->argument->code))->index,
                                          acc[e], st);
        }
    }
    db_free(s->db, acc);
    db_free(s->db, tally);
    db_free(s->db, has);
    if (status != DB_OK) {
        for (i = 0; i < count; i++)
            for (a = 0; a < aggregates; a++)
                db_value_release(s->db, (db_value_t *)(entries + i * stride + offset) + a);
        db_free(s->db, entries);
        return status;
    }
    return DB_OK;
}

/* GROUP BY 2 to COLUMNAR_KEYS columns, each an INTEGER, a DATE or a
 * string the mirror keys: a row's slot combines its keys' slots, each
 * the value's place in its column's span or one more for NULL; groups in
 * order of first appearance, as the scan meets them, for the map (the
 * caller copies string keys out of the mirror). The rest as
 * columnar_group_entries. */
#define COLUMNAR_KEYS 4
static db_status_t columnar_multi_entries(db_stmt_t *s, size_t stride, size_t offset, size_t most,
                                          unsigned char **out, size_t *groups, size_t *early, size_t *at)
{
    db_group_key_t *keys;
    const unsigned char *mask;
    unsigned char *entries;
    unsigned int *row_group;
    size_t nkeys, aggregates, n, i, k, a, slots, count, *entry_of, wanted[DB_MAX_COLUMNS];
    size_t kcol[COLUMNAR_KEYS], kslots[COLUMNAR_KEYS], kmult[COLUMNAR_KEYS];
    int ktype[COLUMNAR_KEYS];
    long klow[COLUMNAR_KEYS], kstep[COLUMNAR_KEYS];
    const long *kkeys[COLUMNAR_KEYS];
    const unsigned char *kvalid[COLUMNAR_KEYS];
    db_status_t status;
    nkeys = ds_vec_size(&s->groups);
    aggregates = ds_vec_size(&s->aggregates);
    if (nkeys < 2 || nkeys > COLUMNAR_KEYS || s->null_keys || nkeys + aggregates > DB_MAX_COLUMNS) return DB_DONE;
    keys = (db_group_key_t *)ds_vec_data(&s->groups);
    for (k = 0; k < nkeys; k++) {
        const db_instruction_t *code;
        if (keys[k].nulled || !keys[k].program || ds_vec_size(&keys[k].program->code) != 1) return DB_DONE;
        code = (const db_instruction_t *)ds_vec_data(&keys[k].program->code);
        if (code->op != OP_COLUMN ||
            (code->result_type != DB_INTEGER && code->result_type != DB_TEXT &&
             (code->result_type != DB_DATE || !db_columnar_typed(DB_DATE))))
            return DB_DONE;
        kcol[k] = code->index;
        ktype[k] = code->result_type;
        kstep[k] = ktype[k] == DB_DATE ? db_columnar_day() : 1;
        wanted[k] = kcol[k];
    }
    for (a = 0; a < aggregates; a++) {
        db_aggregate_t *agg;
        const db_instruction_t *ins;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, a);
        wanted[nkeys + a] = kcol[0];
        if (agg->filter || agg->ordered || agg->distinct) return DB_DONE;
        if (!agg->argument) {
            if (agg->kind != AGG_COUNT) return DB_DONE;
            continue;
        }
        ins = (const db_instruction_t *)ds_vec_data(&agg->argument->code);
        if (ds_vec_size(&agg->argument->code) != 1 || ins->op != OP_COLUMN ||
            (ins->result_type != DB_INTEGER &&
             (!db_columnar_typed(ins->result_type) ||
              (agg->kind != AGG_COUNT && agg->kind != AGG_MIN && agg->kind != AGG_MAX &&
               (agg->kind != AGG_SUM || ins->result_type != DB_DECIMAL)))))
            return DB_DONE;
        if (agg->kind != AGG_COUNT && agg->kind != AGG_SUM && agg->kind != AGG_MIN && agg->kind != AGG_MAX &&
            (agg->kind != AGG_AVG || sizeof(long) < 8))
            return DB_DONE;
        wanted[nkeys + a] = ins->index;
    }
    status = db_columnar_mask(s, wanted, nkeys + aggregates, &mask, &n);
    if (status != DB_OK) return status;
    if (n >= (size_t)DB_INTEGER_MAX) return DB_DONE;
    for (a = 0; a < aggregates; a++) {
        db_aggregate_t *agg;
        const db_instruction_t *ins;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, a);
        if (!agg->argument) continue;
        ins = (const db_instruction_t *)ds_vec_data(&agg->argument->code);
        if (db_columnar_type(s, ins->index) != (int)ins->result_type) return DB_DONE;
    }
    /* Each key's slots: its values' span, and one for NULL. */
    slots = 1;
    for (k = 0; k < nkeys; k++) {
        long high;
        size_t seen;
        unsigned long width;
        if (!db_columnar_column(s, kcol[k], &kkeys[k], &kvalid[k]) ||
            !db_columnar_range(s, kcol[k], &klow[k], &high, &seen) || db_columnar_type(s, kcol[k]) != ktype[k])
            return DB_DONE;
        width = seen ? ((unsigned long)high - (unsigned long)klow[k]) / (unsigned long)kstep[k] + 1 : 0;
        if (width >= COLUMNAR_GROUPS) return DB_DONE;
        kslots[k] = (size_t)width + 1;
        kmult[k] = slots;
        if (slots > (COLUMNAR_GROUPS + 1) / kslots[k]) return DB_DONE;
        slots *= kslots[k];
    }
    if (slots > COLUMNAR_GROUPS || slots > 4 * n + 64) return DB_DONE;
    row_group = (unsigned int *)db_columnar_scratch(s, (n ? n : 1) * sizeof(unsigned int));
    entry_of = row_group ? (size_t *)db_calloc(s->db, slots, sizeof(size_t)) : NULL;
    if (!entry_of) {
        db_clear_error(s->db);
        return DB_DONE;
    }
    count = 0;
    for (i = 0; i < n; i++) {
        size_t d;
        if (!mask[i]) {
            row_group[i] = 0;
            continue;
        }
        d = 0;
        for (k = 0; k < nkeys; k++)
            d += kmult[k] * (kvalid[k][i] ? (size_t)(((unsigned long)kkeys[k][i] - (unsigned long)klow[k]) /
                                                     (unsigned long)kstep[k])
                                          : kslots[k] - 1);
        if (!entry_of[d]) entry_of[d] = ++count;
        row_group[i] = (unsigned int)entry_of[d];
    }
    *early = *at = 0;
    {
        size_t kept, most_seen;
        kept = most_seen = 0;
        for (i = 0; i < n; i++) {
            if (!row_group[i]) continue;
            if (++kept == 1024) {
                *early = most_seen;
                *at = i + 1;
                break;
            }
            if (row_group[i] > most_seen) most_seen = row_group[i];
        }
    }
    if (count >= most) {
        db_free(s->db, entry_of);
        return DB_DONE;
    }
    entries = (unsigned char *)db_calloc(s->db, count ? count : 1, stride);
    if (!entries) {
        db_free(s->db, entry_of);
        db_clear_error(s->db);
        return DB_DONE;
    }
    for (i = 0; i < slots; i++) {
        db_value_t *cells;
        if (!entry_of[i]) continue;
        cells = (db_value_t *)(entries + (entry_of[i] - 1) * stride);
        for (k = 0; k < nkeys; k++) {
            size_t c;
            c = (i / kmult[k]) % kslots[k];
            if (c == kslots[k] - 1) db_value_clear(&cells[k]);
            else if (ktype[k] != DB_TEXT) db_columnar_decode(klow[k] + (long)c * kstep[k], ktype[k], &cells[k]);
            else if (!db_columnar_text(s, kcol[k], klow[k] + (long)c, &cells[k])) db_value_clear(&cells[k]);
        }
    }
    db_free(s->db, entry_of);
    status = columnar_states(s, row_group, n, count, entries, stride, offset);
    if (status != DB_OK) return status;
    *out = entries;
    *groups = count;
    return DB_OK;
}

static db_status_t columnar_group_entries(db_stmt_t *s, size_t stride, size_t offset, size_t most, int dates,
                                          unsigned char **out, size_t *groups, size_t *null_entry, size_t *early,
                                          size_t *at)
{
    db_group_key_t *group;
    const db_instruction_t *code;
    const long *keys;
    const unsigned char *key_valid, *mask;
    unsigned char *entries;
    unsigned int *row_group;       /* A row's entry + 1; 0: the WHERE drops it. */
    size_t *entry_of, n, i, a, aggregates, column, count, span, null_e, seen, wanted[DB_MAX_COLUMNS];
    long low, high, modulo, step;
    int key_type;
    size_t nkeys;
    db_status_t status;
    nkeys = ds_vec_size(&s->groups);
    if (nkeys > 1) {
        /* Only for the map's caller, which copies string keys. */
        *null_entry = 0;
        if (!(dates & 2)) return DB_DONE;
        return columnar_multi_entries(s, stride, offset, most, out, groups, early, at);
    }
    if (nkeys != 1 || s->null_keys || !(-7 % 2 == -1 && -7 / 2 == -3)) return DB_DONE;
    group = (db_group_key_t *)ds_vec_data(&s->groups);
    if (group->nulled || !group->program) return DB_DONE;
    code = (const db_instruction_t *)ds_vec_data(&group->program->code);
    modulo = 0;
    /* An INTEGER key, a DATE's (keys a day apart: a step each), or a
     * string's (its dictionary's codes, from 0). */
    key_type = DB_INTEGER;
    step = 1;
    if (ds_vec_size(&group->program->code) == 1 && code[0].op == OP_COLUMN &&
        (code[0].result_type == DB_INTEGER ||
         ((dates & 1) && code[0].result_type == DB_DATE && db_columnar_typed(DB_DATE)) ||
         ((dates & 2) && code[0].result_type == DB_TEXT))) {
        column = code[0].index;
        key_type = code[0].result_type;
        if (key_type == DB_DATE) step = db_columnar_day();
    }
    else if (ds_vec_size(&group->program->code) == 3 && code[0].op == OP_COLUMN &&
             code[0].result_type == DB_INTEGER && code[1].op == OP_LITERAL && code[1].value.type == DB_INTEGER &&
             code[1].value.u.basic.integer != 0 && code[2].op == OP_REM) {
        column = code[0].index;
        modulo = code[1].value.u.basic.integer;
    } else return DB_DONE;
    aggregates = ds_vec_size(&s->aggregates);
    if (aggregates >= DB_MAX_COLUMNS) return DB_DONE;
    wanted[0] = column;
    for (a = 0; a < aggregates; a++) {
        db_aggregate_t *agg;
        const db_instruction_t *ins;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, a);
        wanted[a + 1] = column;
        if (agg->filter || agg->ordered || agg->distinct) return DB_DONE;
        if (!agg->argument) {
            if (agg->kind != AGG_COUNT) return DB_DONE;
            continue;
        }
        ins = (const db_instruction_t *)ds_vec_data(&agg->argument->code);
        /* COUNT, MIN and MAX of any column the mirror keys; the others of
         * INTEGERs. */
        if (ds_vec_size(&agg->argument->code) != 1 || ins->op != OP_COLUMN ||
            (ins->result_type != DB_INTEGER &&
             (!db_columnar_typed(ins->result_type) ||
              (agg->kind != AGG_COUNT && agg->kind != AGG_MIN && agg->kind != AGG_MAX &&
               (agg->kind != AGG_SUM || ins->result_type != DB_DECIMAL)))))
            return DB_DONE;
        /* AVG's total takes 62 bits. */
        if (agg->kind != AGG_COUNT && agg->kind != AGG_SUM && agg->kind != AGG_MIN && agg->kind != AGG_MAX &&
            (agg->kind != AGG_AVG || sizeof(long) < 8))
            return DB_DONE;
        wanted[a + 1] = ins->index;
    }
    status = db_columnar_mask(s, wanted, aggregates + 1, &mask, &n);
    if (status != DB_OK) return status;
    /* COUNTs below the INTEGER range's end, as the row path keeps them. */
    if (n >= (size_t)DB_INTEGER_MAX || !db_columnar_column(s, column, &keys, &key_valid) ||
        !db_columnar_range(s, column, &low, &high, &seen) || db_columnar_type(s, column) != key_type)
        return DB_DONE;
    for (a = 0; a < aggregates; a++) {
        db_aggregate_t *agg;
        const db_instruction_t *ins;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, a);
        if (!agg->argument) continue;
        ins = (const db_instruction_t *)ds_vec_data(&agg->argument->code);
        if (db_columnar_type(s, ins->index) != (int)ins->result_type) return DB_DONE;
    }
    /* The keys' span, from the column's range: an entry index each, when
     * dense enough. A remainder keeps the sign of the column's value, and
     * a magnitude below the divisor's and the value's. */
    if (modulo && seen) {
        long r;
        r = (long)((modulo < 0 ? 0UL - (unsigned long)modulo : (unsigned long)modulo) - 1UL);
        low = low >= 0 ? 0 : (low > -r ? low : -r);
        high = high <= 0 ? 0 : (high < r ? high : r);
    }
    /* high - low as an unsigned difference: exact, as 0 <= high - low. */
    span = 0;
    if (seen) {
        unsigned long width;
        width = ((unsigned long)high - (unsigned long)low) / (unsigned long)step;
        if (width >= COLUMNAR_GROUPS) span = COLUMNAR_GROUPS + 1;
        else span = (size_t)width + 1;
    }
    if (span > COLUMNAR_GROUPS || span > 4 * n + 64) return DB_DONE;
    row_group = (unsigned int *)db_columnar_scratch(s, (n ? n : 1) * sizeof(unsigned int));
    entry_of = row_group ? (size_t *)db_calloc(s->db, span + 1, sizeof(size_t)) : NULL;
    if (!entry_of) {
        db_clear_error(s->db);
        return DB_DONE;
    }
    /* Entries in order of first appearance; the NULL group's too. */
    count = 0;
    null_e = 0;
    for (i = 0; i < n; i++) {
        size_t d;
        if (!mask[i]) {
            row_group[i] = 0;
            continue;
        }
        if (!key_valid[i]) {
            if (!null_e) null_e = ++count;
            row_group[i] = (unsigned int)null_e;
            continue;
        }
        d = (size_t)(((unsigned long)(modulo ? keys[i] % modulo : keys[i]) - (unsigned long)low) /
                     (unsigned long)step);
        if (!entry_of[d]) entry_of[d] = ++count;
        row_group[i] = (unsigned int)entry_of[d];
    }
    /* Where the scan would presize its map (presize_groups): at the
     * 1024th row it keeps, with the groups of the rows before it. */
    *early = *at = 0;
    {
        size_t kept, most_seen;
        kept = most_seen = 0;
        for (i = 0; i < n; i++) {
            if (!row_group[i]) continue;
            if (++kept == 1024) {
                *early = most_seen;
                *at = i + 1;
                break;
            }
            if (row_group[i] > most_seen) most_seen = row_group[i];
        }
    }
    /* The scan keeps its groups in order while room for one more group
     * remains, checked at every row: fewer than `most`, to be sure. */
    if (count >= most) {
        db_free(s->db, entry_of);
        return DB_DONE;
    }
    entries = (unsigned char *)db_calloc(s->db, count ? count : 1, stride);
    if (!entries) {
        db_free(s->db, entry_of);
        db_clear_error(s->db);
        return DB_DONE;
    }
    for (i = 0; i < span; i++)
        if (entry_of[i]) {
            db_value_t *key;
            key = (db_value_t *)(entries + (entry_of[i] - 1) * stride);
            if (key_type != DB_TEXT) db_columnar_decode(low + (long)i * step, key_type, key);
            else if (!db_columnar_text(s, column, low + (long)i, key)) db_value_clear(key);
        }
    db_free(s->db, entry_of);
    if (null_e) db_value_clear((db_value_t *)(entries + (null_e - 1) * stride));
    status = columnar_states(s, row_group, n, count, entries, stride, offset);
    if (status != DB_OK) return status;
    *out = entries;
    *groups = count;
    *null_entry = null_e;
    return DB_OK;
}

/* hash_groups' groups from the column mirror: the map, filled in the
 * order the groups first appear, read as hash_groups reads it. */
static db_status_t columnar_hash_groups(db_stmt_t *s)
{
    db_map_t map;
    unsigned char *entries;
    size_t count, null_e, i, offset, stride, one, cursor, width, early, at;
    const void *stored_key;
    void *stored_value;
    db_status_t status;
    width = s->aggregate_state_bytes;
    offset = (sizeof(db_value_t) + 15) / 16 * 16;
    stride = (offset + width + 15) / 16 * 16;
    s->db->mirror_pins++;
    status = columnar_group_entries(s, stride, offset, (size_t)-1, 1, &entries, &count, &null_e, &early, &at);
    s->db->mirror_pins--;
    if (status != DB_OK) return status;
    one = 1;
    status = db_tuple_map(s, &map, &one, width, DB_MAP_ROLE_GROUP);
    if (status != DB_OK) {
        db_free(s->db, entries);
        return status;
    }
    for (i = 0; i < count && status == DB_OK; i++) {
        void *slot;
        slot = db_map_emplace(&map, entries + i * stride, NULL);
        if (!slot) status = db_alloc_error(s->db);
        else memcpy(slot, entries + i * stride + offset, width);
    }
    db_free(s->db, entries);
    cursor = 0;
    while (status == DB_OK && db_map_next(&map, &cursor, &stored_key, &stored_value))
        status = finish_group(s, (const db_value_t *)stored_key, (db_value_t *)stored_value);
    db_map_destroy(&map);
    return status;
}

static db_status_t hash_groups(db_stmt_t *s)
{
    db_map_t map;
    size_t i, n, cursor;
    const db_value_t *row;
    db_group_key_t *groups;
    db_value_t cells[DB_MAX_COLUMNS + 1], *state;
    const void *stored_key;
    void *stored_value;
    db_status_t status;
    status = columnar_hash_groups(s);
    if (status != DB_DONE) return status;
    n = ds_vec_size(&s->groups);
    groups = (db_group_key_t *)ds_vec_data(&s->groups);
    status = db_tuple_map(s, &map, &n, s->aggregate_state_bytes, DB_MAP_ROLE_GROUP);
    if (status != DB_OK) return status;
    while ((status = source_next(s, &row)) == DB_ROW) {
        for (i = 0; i < n; i++) {
            status = group_value(s, &groups[i], row, &cells[i]);
            if (status != DB_OK) break;
        }
        if (status != DB_OK) break;
        state = (db_value_t *)db_map_get(&map, cells);
        if (!state) {
            state = (db_value_t *)db_map_emplace(&map, cells, NULL);
            if (!state) { status = db_alloc_error(s->db); break; }
            init_aggregates(s, state);
        }
        status = accumulate(s, state, row, cells);
        if (status != DB_OK) break;
    }
    if (status == DB_DONE) {
        status = DB_OK;
        cursor = 0;
        while (db_map_next(&map, &cursor, &stored_key, &stored_value)) {
            status = finish_group(s, (const db_value_t *)stored_key, (db_value_t *)stored_value);
            if (status != DB_OK) break;
        }
    }
    db_map_destroy(&map);
    return status;
}

/* The lookahead lasts until the next sort read. Keys and TEXT extrema
 * have separate ownership for the duration of a group. */
typedef struct db_group_cursor {
    db_stmt_t sort;
    db_value_t *state, *keys;
    const db_value_t *pending;
    db_text_block_t *key_text;
} db_group_cursor_t;

static db_status_t open_aggregate_sets(db_stmt_t *s)
{
    size_t i;
    db_aggregate_t *agg;
    db_status_t status;
    if (s->sort_memory || s->group_input) return DB_OK;
    s->aggregate_key_width = ds_vec_size(&s->groups) + 1;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (!agg->distinct) continue;
        agg->seen = (db_map_t *)db_calloc(s->db, 1, sizeof(*agg->seen));
        if (!agg->seen) return db_alloc_error(s->db);
        status = db_tuple_map(s, agg->seen, &s->aggregate_key_width, 0, DB_MAP_ROLE_DISTINCT);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static void clear_group_values(db_stmt_t *s, db_group_cursor_t *g)
{
    size_t i;
    db_free_text(s->db, &g->key_text);
    if (g->state)
        for (i = 0; i < ds_vec_size(&s->aggregates); i++)
            db_value_release(s->db, &g->state[i]);
}

static void hybrid_close(db_stmt_t *s);

void db_close_groups(db_stmt_t *s)
{
    size_t i;
    db_group_cursor_t *g;
    db_aggregate_t *agg;
    s->aggregate_values = NULL;
    hybrid_close(s);
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        db_distinct_close(s, agg);
        db_ordered_close(s, agg);
        if (agg->seen) {
            db_map_destroy(agg->seen);
            db_free(s->db, agg->seen);
            agg->seen = NULL;
        }
    }
    db_free_text(s->db, &s->seen_text);
    g = s->group_cursor;
    if (!g) return;
    clear_group_values(s, g);
    db_sort_close(&g->sort);
    ds_vec_destroy(&g->sort.results);
    ds_vec_destroy(&g->sort.order);
    db_free(s->db, g->sort.candidate);
    db_free(s->db, g->state);
    db_free(s->db, g->keys);
    db_free(s->db, g);
    s->group_cursor = NULL;
}

/* The group cursor; unless groups come in order, its sort of rows by key. */
static db_status_t open_group_sort(db_stmt_t *s)
{
    db_group_cursor_t *g;
    db_stmt_t *sort;
    db_order_t order;
    db_value_t *cells;
    size_t n, a, i;
    db_status_t status;
    g = (db_group_cursor_t *)db_calloc(s->db, 1, sizeof(*g));
    if (!g) return db_alloc_error(s->db);
    s->group_cursor = g;
    sort = &g->sort;
    n = ds_vec_size(&s->groups);
    a = ds_vec_size(&s->aggregates);
    sort->db = s->db;
    g->state = (db_value_t *)db_calloc(s->db, 1, s->aggregate_state_bytes);
    g->keys = (db_value_t *)db_calloc(s->db, n + 1, sizeof(*g->keys));
    if (!g->state || !g->keys) return db_alloc_error(s->db);
    if (s->group_input) return DB_OK;
    sort->sort_memory = s->sort_memory;
    sort->temp_directory = s->temp_directory;
    sort->result_width = n + a + s->ordered_width + 1;
    ds_vec_init(&sort->results, sort->result_width * sizeof(*cells), &s->db->context);
    ds_vec_init(&sort->order, sizeof(order), &s->db->context);
    cells = (db_value_t *)db_calloc(s->db, sort->result_width, sizeof(*cells));
    sort->candidate = cells;
    status = cells ? DB_OK : db_alloc_error(s->db);
    memset(&order, 0, sizeof(order));
    order.nulls_first = 1;
    for (i = 0; status == DB_OK && i <= n; i++) {
        order.slot = i == n ? n + a + s->ordered_width : i;
        if (ds_vec_push(&sort->order, &order) != DS_OK) status = db_alloc_error(s->db);
    }
    return status;
}

/* Append a source row's keys (given, or computed when keys is NULL) and
 * aggregate inputs to the group sort. */
static db_status_t group_record(db_stmt_t *s, const db_value_t *row, const db_value_t *keys, size_t *ordinal)
{
    db_group_cursor_t *g;
    db_group_key_t *group;
    db_aggregate_t *agg;
    db_value_t *cells;
    size_t n, a, i;
    db_status_t status;
    g = s->group_cursor;
    cells = g->sort.candidate;
    n = ds_vec_size(&s->groups);
    a = ds_vec_size(&s->aggregates);
    status = DB_OK;
    if (keys) memcpy(cells, keys, n * sizeof(*cells));
    for (i = 0; !keys && i < n && status == DB_OK; i++) {
        group = (db_group_key_t *)ds_vec_at(&s->groups, i);
        status = group_value(s, group, row, &cells[i]);
    }
    for (i = 0; i < a && status == DB_OK; i++) {
        int included;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        status = aggregate_input(s, agg, row, &cells[n+i], &included);
        if (status != DB_OK || !agg->ordered) continue;
        /* Ordered aggregates also record their sort keys and extra input. */
        if (cells[n+i].type != DB_NULL ||
            (included && (agg->kind == AGG_ARRAY_AGG || DB_DOCUMENT_ARRAY_AGG(agg->kind))))
            status = db_ordered_inputs(s, agg, row, &cells[n + a + agg->ordered->extra_offset]);
        else {
            size_t k;
            for (k = 0; k <= agg->ordered->count; k++)
                db_value_clear(&cells[n + a + agg->ordered->extra_offset + k]);
        }
    }
    if (status != DB_OK) return status;
    if (*ordinal > (size_t)LONG_MAX) return db_fail(s->db, DB_LIMIT, 0, "group input ordinal exceeds host range");
    cells[n + a + s->ordered_width].type = DB_INTEGER;
    cells[n + a + s->ordered_width].u.basic.integer = (long)(*ordinal)++;
    return db_sort_append(&g->sort, cells);
}

static db_status_t open_groups(db_stmt_t *s)
{
    const db_value_t *row;
    size_t ordinal;
    db_status_t status;
    status = open_group_sort(s);
    if (status != DB_OK || s->group_input) return status;
    ordinal = 0;
    while (status == DB_OK && (status = source_next(s, &row)) == DB_ROW)
        status = group_record(s, row, NULL, &ordinal);
    if (status == DB_DONE) {
        db_drop_join_hashes(s);
        status = db_sort_finish(&s->group_cursor->sort);
    }
    s->group_sort_stats = s->group_cursor->sort.sort_stats;
    return status;
}

/* A pending source row stays valid until the next source read. Copy the
 * group's keys before advancing. The aggregate state owns TEXT extrema. */
static db_status_t fold_input_group(db_stmt_t *s, db_group_cursor_t *g)
{
    unsigned long id;
    size_t i, n;
    db_group_key_t *keys;
    db_status_t status;
    if (!g->pending) {
        /* A read that finds no row may still point at the last row it
         * read and rejected: no group of it. */
        status = source_next(s, &g->pending);
        if (status != DB_ROW) {
            g->pending = NULL;
            return status;
        }
    }
    id = s->left_id;
    keys = (db_group_key_t *)ds_vec_data(&s->groups);
    n = ds_vec_size(&s->groups);
    for (i = 0; i < n; i++) {
        status = group_value(s, &keys[i], g->pending, &g->keys[i]);
        if (status != DB_OK) return status;
    }
    status = db_hold_text(s->db, g->keys, n, &g->key_text);
    if (status != DB_OK) return status;
    do {
        status = accumulate(s, g->state, g->pending, g->keys);
        if (status != DB_OK) return status;
        g->pending = NULL;
        if (s->group_input == DB_GROUP_SINGLE_ROW) break;
        status = source_next(s, &g->pending);
        if (status == DB_DONE) { g->pending = NULL; break; }
        if (status != DB_ROW) {
            g->pending = NULL;
            return status;
        }
    } while (s->left_id == id);
    return DB_OK;
}

/* Return a completed group that passed HAVING. The next call reuses state. */
static db_status_t fold_sorted_group(db_stmt_t *s, db_group_cursor_t *g)
{
    db_aggregate_t *agg;
    size_t i, n;
    db_status_t status;
    n = ds_vec_size(&s->groups);
    if (!g->pending) {
        status = db_sort_next_record(&g->sort, &g->pending);
        if (status != DB_ROW) return status;
    }
    db_rewind_text(s);
    memcpy(g->keys, g->pending, n * sizeof(*g->keys));
    status = db_hold_text(s->db, g->keys, n, &g->key_text);
    if (status != DB_OK) return status;
    do {
        for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
            agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
            if (agg->ordered)
                status = db_ordered_add(s, agg, &g->pending[n+i],
                    &g->pending[n + ds_vec_size(&s->aggregates) + agg->ordered->extra_offset]);
            else status = aggregate_step(s, agg, &g->state[i], g->pending[n+i], g->keys);
            if (status != DB_OK) return status;
        }
        status = db_sort_next_record(&g->sort, &g->pending);
        if (status != DB_ROW && status != DB_DONE) return status;
    } while (g->pending && !tuple_compare(g->keys, g->pending, n));
    return DB_OK;
}

static db_status_t next_group(db_stmt_t *s)
{
    db_group_cursor_t *g;
    db_status_t status;
    g = s->group_cursor;
    for (;;) {
        clear_group_values(s, g);
        init_aggregates(s, g->state);
        status = s->group_input ? fold_input_group(s, g) : fold_sorted_group(s, g);
        if (status != DB_OK) return status;
        status = db_distinct_finish(s, g->state);
        if (status == DB_OK) status = db_ordered_finish(s, g->state);
        if (status == DB_OK) status = finish_averages(s, g->state);
        if (status != DB_OK) return status;
        s->aggregate_values = g->state;
        status = predicate(s, s->having_predicate, g->keys);
        if (status != DB_DONE) return status;
    }
}

/* Grouping by hashing within the sort memory budget: when a query needs
 * no per-group sort (ordered or DISTINCT aggregates) and its groups do not
 * arrive in order. */
int db_hybrid_grouping(const db_stmt_t *s)
{
    size_t i;
    if (!s->sort_memory || s->group_input || s->has_ordered || s->null_keys || !ds_vec_size(&s->groups))
        return 0;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++)
        if (((const db_aggregate_t *)ds_vec_at((ds_vec_t *)&s->aggregates, i))->distinct) return 0;
    return 1;
}

/* Hybrid hash aggregation. Groups enter a map while its estimated size
 * fits the sort memory budget; after that, rows of groups the map lacks go
 * to the group sort and fold there, as in sorted grouping. The map owns
 * its keys' text and its TEXT extrema until the statement closes its
 * groups; output copies what it keeps. */
/* After the first rows of a scan of a resident table: when they started
 * many groups, size the map for the whole input now rather than doubling
 * through it, within the grouping budget. */
/* GROUP BY one key whose values are INTEGERs: an open-addressed table of
 * the key words finds each group's entry. Entries keep the swiss map's
 * layout, the key cell and then the aggregate states, densely in the
 * order the groups first appear. A key of another type, or a group that
 * would pass the memory budget, moves the groups into the swiss map,
 * which goes on from there. */
typedef struct db_int_groups {
    long *keys;
    size_t *slots;                 /* Entry + 1; 0 is empty. */
    unsigned long mask;            /* Table size - 1, or 0 before the first key. */
    unsigned char *entries;
    size_t count, capacity, stride, offset;
    size_t null_entry;             /* The NULL group's entry + 1, or 0. */
} db_int_groups_t;

static void int_groups_free(db_stmt_t *s)
{
    db_int_groups_t *g;
    g = s->int_groups;
    if (!g) return;
    db_free(s->db, g->keys);
    db_free(s->db, g->slots);
    db_free(s->db, g->entries);
    db_free(s->db, g);
    s->int_groups = NULL;
}

/* A table of at least `keys` keys at most half full, and room for as many
 * entries. */
static db_status_t int_groups_reserve(db_stmt_t *s, size_t keys)
{
    db_int_groups_t *g;
    unsigned char *entries;
    long *table;
    size_t *slots, size, i, j;
    const db_value_t *key;
    g = s->int_groups;
    if (keys > g->capacity) {
        if (keys > DB_NONE / g->stride) return db_fail(s->db, DB_LIMIT, 0, "too many groups");
        entries = (unsigned char *)db_alloc(s->db, keys * g->stride);
        if (!entries) return db_alloc_error(s->db);
        if (g->count) memcpy(entries, g->entries, g->count * g->stride);
        db_free(s->db, g->entries);
        g->entries = entries;
        g->capacity = keys;
    }
    for (size = 64; size < 2 * keys; size *= 2) {
        if (size > DB_NONE / 4 / sizeof(*slots)) return db_fail(s->db, DB_LIMIT, 0, "too many groups");
    }
    if (size <= (size_t)g->mask + 1 && g->mask) return DB_OK;
    table = (long *)db_alloc(s->db, size * sizeof(*table));
    slots = (size_t *)db_calloc(s->db, size, sizeof(*slots));
    if (!table || !slots) {
        db_free(s->db, table);
        db_free(s->db, slots);
        return db_alloc_error(s->db);
    }
    for (i = 0; i < g->count; i++) {
        key = (const db_value_t *)(g->entries + i * g->stride);
        if (key->type != DB_INTEGER) continue;
        j = int_bucket(key->u.basic.integer, (unsigned long)(size - 1));
        while (slots[j]) j = (j + 1) & (size - 1);
        table[j] = key->u.basic.integer;
        slots[j] = i + 1;
    }
    db_free(s->db, g->keys);
    db_free(s->db, g->slots);
    g->keys = table;
    g->slots = slots;
    g->mask = (unsigned long)(size - 1);
    return DB_OK;
}

static db_status_t int_groups_open(db_stmt_t *s)
{
    db_int_groups_t *g;
    g = (db_int_groups_t *)db_calloc(s->db, 1, sizeof(*g));
    if (!g) return db_alloc_error(s->db);
    g->offset = (sizeof(db_value_t) + 15) / 16 * 16;
    g->stride = (g->offset + s->aggregate_state_bytes + 15) / 16 * 16;
    s->int_groups = g;
    return DB_OK;
}

/* The states of an INTEGER or NULL key's group, made when new (*added);
 * NULL when the key needs the swiss map, or on an error (status). */
static db_value_t *int_group(db_stmt_t *s, const db_value_t *key, int *added, db_status_t *status)
{
    db_int_groups_t *g;
    unsigned char *entry;
    size_t j;
    long k;
    g = s->int_groups;
    *added = 0;
    j = 0;
    k = 0;
    if (key->type == DB_INTEGER) {
        k = key->u.basic.integer;
        if (g->mask) {
            j = int_bucket(k, g->mask);
            while (g->slots[j]) {
                if (g->keys[j] == k) return (db_value_t *)(g->entries + (g->slots[j] - 1) * g->stride + g->offset);
                j = (j + 1) & g->mask;
            }
        }
    } else if (key->type == DB_NULL) {
        if (g->null_entry) return (db_value_t *)(g->entries + (g->null_entry - 1) * g->stride + g->offset);
    } else return NULL;
    if (g->count == g->capacity || (key->type == DB_INTEGER && 2 * (g->count + 1) > (size_t)g->mask + 1)) {
        *status = int_groups_reserve(s, g->count < 32 ? 64 : 2 * g->count);
        if (*status != DB_OK) return NULL;
        if (key->type == DB_INTEGER) {
            j = int_bucket(k, g->mask);
            while (g->slots[j]) j = (j + 1) & g->mask;
        }
    }
    entry = g->entries + g->count * g->stride;
    memcpy(entry, key, sizeof(*key));
    if (key->type == DB_INTEGER) {
        g->keys[j] = k;
        g->slots[j] = g->count + 1;
    } else g->null_entry = g->count + 1;
    g->count++;
    *added = 1;
    return (db_value_t *)(entry + g->offset);
}

/* The groups move into the swiss map, which takes over. */
static db_status_t int_groups_spill(db_stmt_t *s)
{
    db_int_groups_t *g;
    unsigned char *entry;
    void *state;
    size_t i;
    g = s->int_groups;
    for (i = 0; i < g->count; i++) {
        entry = g->entries + i * g->stride;
        state = db_map_emplace(&s->hybrid_map, entry, NULL);
        if (!state) {
            /* The groups not moved yet still need their states released. */
            memmove(g->entries, entry, (g->count - i) * g->stride);
            g->count -= i;
            g->mask = 0;
            return db_alloc_error(s->db);
        }
        memcpy(state, entry + g->offset, s->aggregate_state_bytes);
    }
    g->count = 0;
    int_groups_free(s);
    return DB_OK;
}

static void presize_groups(db_stmt_t *s, size_t entry, size_t used)
{
    size_t groups, slots, scanned;
    double expect;
    if (!s->table || s->table->disk || DB_VSIZE(&s->joins) || s->compound || s->plain_scan != 1) return;
    groups = s->int_groups ? s->int_groups->count : db_map_size(&s->hybrid_map);
    scanned = s->position;
    slots = DB_VSIZE(&s->table->rows);
    if (groups < 256 || !scanned || scanned >= slots || used > s->sort_memory) return;
    expect = (double)groups * (double)slots / (double)scanned;
    if (expect > (double)((s->sort_memory - used) / entry + groups))
        expect = (double)((s->sort_memory - used) / entry + groups);
    /* A failed reservation leaves the map growing as before. */
    if (expect > (double)groups && s->int_groups) {
        if (int_groups_reserve(s, (size_t)expect) != DB_OK) db_clear_error(s->db);
    } else if (expect > (double)groups && db_map_reserve(&s->hybrid_map, (size_t)expect) != DS_OK)
        db_clear_error(s->db);
}

/* presize_groups as the scan calls it before its row `at`, its groups
 * taking `used` bytes: a plain scan (the mirror reads only tables it would scan
 * so), at that position. */
static void presize_at(db_stmt_t *s, size_t entry, size_t used, size_t at)
{
    size_t position;
    int plain;
    position = s->position;
    plain = s->plain_scan;
    s->position = at;
    if (!plain) s->plain_scan = 1;
    presize_groups(s, entry, used);
    s->position = position;
    s->plain_scan = plain;
}

/* The mirror's groups, `count` entries of `width` key cells and states
 * at `offset`, moved into the hybrid map as the scan would move them:
 * the groups of its first rows, then the map presized as the scan
 * presizes it at row `at`, then the rest; string keys copied into the
 * statement's held text. String keys take room as the scan's do: a group
 * past the budget would have sent the scan to a sort, so then DB_DONE
 * and the scan runs instead. The entries are freed either way. */
static db_status_t columnar_map_groups(db_stmt_t *s, unsigned char *entries, size_t count, size_t stride,
                                       size_t offset, size_t width, size_t entry, size_t early, size_t at)
{
    size_t i, k, used, made;
    db_status_t status;
    used = made = 0;
    for (i = 0; i < count; i++) {
        const db_value_t *cells;
        size_t text;
        cells = (const db_value_t *)(entries + i * stride);
        text = 0;
        for (k = 0; k < width; k++)
            if (db_is_string(cells[k].type)) text += cells[k].u.basic.text.size + sizeof(db_text_block_t);
        if (used + entry + text > s->sort_memory) {
            size_t a;
            for (i = 0; i < count; i++)
                for (a = 0; a < ds_vec_size(&s->aggregates); a++)
                    db_value_release(s->db, (db_value_t *)(entries + i * stride + offset) + a);
            db_free(s->db, entries);
            return DB_DONE;
        }
        used += entry + text;
        if (i + 1 == early) made = used;
    }
    status = DB_OK;
    for (i = 0; i < count; i++) {
        void *state;
        db_value_t *cells;
        int strings;
        if (at && i == early) presize_at(s, entry, made, at);
        cells = (db_value_t *)(entries + i * stride);
        strings = 0;
        for (k = 0; k < width; k++) strings |= db_is_string(cells[k].type);
        if (strings) {
            status = db_hold_text(s->db, cells, width, &s->hybrid_text);
            if (status != DB_OK) break;
        }
        state = db_map_emplace(&s->hybrid_map, cells, NULL);
        if (!state) {
            status = db_alloc_error(s->db);
            break;
        }
        memcpy(state, entries + i * stride + offset, s->aggregate_state_bytes);
    }
    if (status == DB_OK && at && early == count) presize_at(s, entry, made, at);
    /* The states not moved into the map: released. */
    for (; i < count; i++) {
        size_t a;
        for (a = 0; a < ds_vec_size(&s->aggregates); a++)
            db_value_release(s->db, (db_value_t *)(entries + i * stride + offset) + a);
    }
    db_free(s->db, entries);
    return status;
}

static db_status_t hybrid_build(db_stmt_t *s)
{
    db_value_t cells[DB_MAX_COLUMNS + 1], *state;
    const db_value_t *row;
    db_group_key_t *groups;
    size_t i, n, used, entry, text, ordinal, seen, made;
    db_status_t status;
    n = ds_vec_size(&s->groups);
    groups = (db_group_key_t *)ds_vec_data(&s->groups);
    s->hybrid_width = n;
    status = db_tuple_map(s, &s->hybrid_map, &s->hybrid_width, s->aggregate_state_bytes, DB_MAP_ROLE_GROUP);
    if (status != DB_OK) return status;
    s->hybrid_phase = 1;
    s->hybrid_cursor = 0;
    /* A slot of a map at most half full, and its share of the control bytes. */
    entry = 2 * (n * sizeof(db_value_t) + s->aggregate_state_bytes + 1);
    used = ordinal = seen = made = 0;
    s->hashing_groups = 1;
    if (n == 1 && int_groups_open(s) != DB_OK) db_clear_error(s->db);
    if (s->int_groups && !s->group_cursor) {
        /* From the column mirror, when every group fits the budget as the
         * scan below would keep them. */
        unsigned char *entries;
        size_t count, null_e, early, at;
        s->db->mirror_pins++;
        status = columnar_group_entries(s, s->int_groups->stride, s->int_groups->offset, s->sort_memory / entry, 3,
                                        &entries, &count, &null_e, &early, &at);
        if (status == DB_OK) {
            const db_value_t *first;
            db_free(s->db, s->int_groups->entries);
            s->int_groups->entries = entries;
            s->int_groups->count = s->int_groups->capacity = count;
            s->int_groups->null_entry = null_e;
            /* DATE and string keys: the scan leaves these groups at its
             * first row, for the map, which takes them in the same order
             * and grows as the scan grows it. A string key's bytes are
             * the mirror's until the map holds a copy: still pinned. */
            first = count ? (const db_value_t *)entries : NULL;
            if (first && null_e == 1 && count > 1) first = (const db_value_t *)(entries + s->int_groups->stride);
            if (first && (first->type == DB_DATE || first->type == DB_TEXT)) {
                db_int_groups_t *g;
                g = s->int_groups;
                g->entries = NULL;
                g->count = 0;
                {
                    size_t stride, offset;
                    stride = g->stride;
                    offset = g->offset;
                    int_groups_free(s);
                    status = columnar_map_groups(s, entries, count, stride, offset, 1, entry, early, at);
                }
                if (status == DB_DONE) {
                    /* Past the budget: the scan, from empty groups. */
                    int_groups_free(s);
                    status = int_groups_open(s);
                    if (status != DB_OK) db_clear_error(s->db);
                    status = DB_DONE;
                }
            }
        }
        s->db->mirror_pins--;
        if (status == DB_OK) {
            s->hashing_groups = 0;
            db_drop_join_hashes(s);
            return DB_OK;
        }
        if (status != DB_DONE) {
            s->hashing_groups = 0;
            return status;
        }
    }
    if (n >= 2 && !s->group_cursor) {
        /* Several keys: the mirror's groups into the map, as above. */
        unsigned char *entries;
        size_t count, null_e, early, at, offset;
        offset = n * sizeof(db_value_t);
        s->db->mirror_pins++;
        status = columnar_group_entries(s, offset + s->aggregate_state_bytes, offset, s->sort_memory / entry, 3,
                                        &entries, &count, &null_e, &early, &at);
        if (status == DB_OK)
            status = columnar_map_groups(s, entries, count, offset + s->aggregate_state_bytes, offset, n, entry,
                                         early, at);
        s->db->mirror_pins--;
        if (status == DB_OK) {
            s->hashing_groups = 0;
            db_drop_join_hashes(s);
            return DB_OK;
        }
        if (status != DB_DONE) {
            s->hashing_groups = 0;
            return status;
        }
    }
    while ((status = source_next(s, &row)) == DB_ROW) {
        int strings;
        strings = 0;
        for (i = 0; i < n; i++) {
            status = group_value(s, &groups[i], row, &cells[i]);
            if (status != DB_OK) break;
            strings |= db_is_string(cells[i].type);
        }
        if (status != DB_OK) break;
        if (++seen == 1024 && !s->group_cursor) presize_groups(s, entry, used);
        if (s->int_groups) {
            int added = 0;
            state = used + entry <= s->sort_memory ? int_group(s, cells, &added, &status) : NULL;
            if (status != DB_OK) break;
            if (state) {
                if (added) {
                    init_aggregates(s, state);
                    used += entry;
                    made++;
                }
                status = accumulate(s, state, row, cells);
                if (status != DB_OK) break;
                continue;
            }
            status = int_groups_spill(s);
            if (status != DB_OK) break;
        }
        if (!strings && !s->group_cursor && used + entry <= s->sort_memory) {
            /* Keys without text need no copy: one probe finds or adds.
             * Emplace stages a copy of the key first, so while most rows
             * find their group a lookup comes first. */
            bool inserted;
            state = 2 * made < seen ? (db_value_t *)db_map_get(&s->hybrid_map, cells) : NULL;
            inserted = 0;
            if (!state) state = (db_value_t *)db_map_emplace(&s->hybrid_map, cells, &inserted);
            if (!state) { status = db_alloc_error(s->db); break; }
            if (inserted) {
                init_aggregates(s, state);
                used += entry;
                made++;
            }
            status = accumulate(s, state, row, cells);
            if (status != DB_OK) break;
            continue;
        }
        state = (db_value_t *)db_map_get(&s->hybrid_map, cells);
        if (!state && !s->group_cursor) {
            for (i = 0, text = 0; i < n; i++)
                if (db_is_string(cells[i].type)) text += cells[i].u.basic.text.size + sizeof(db_text_block_t);
            if (used + entry + text > s->sort_memory) {
                status = open_group_sort(s);
                if (status != DB_OK) break;
            } else {
                status = db_hold_text(s->db, cells, n, &s->hybrid_text);
                if (status != DB_OK) break;
                state = (db_value_t *)db_map_emplace(&s->hybrid_map, cells, NULL);
                if (!state) { status = db_alloc_error(s->db); break; }
                init_aggregates(s, state);
                used += entry + text;
            }
        }
        status = state ? accumulate(s, state, row, cells) : group_record(s, row, cells, &ordinal);
        if (status != DB_OK) break;
    }
    s->hashing_groups = 0;
    if (status != DB_DONE) return status;
    db_drop_join_hashes(s);
    if (!s->group_cursor) return DB_OK;
    status = db_sort_finish(&s->group_cursor->sort);
    s->group_sort_stats = s->group_cursor->sort.sort_stats;
    return status;
}

/* The next group that passes HAVING: the map's, then the sorted rest. */
static db_status_t hybrid_next(db_stmt_t *s, const db_value_t **keys)
{
    const void *stored_key;
    void *stored_value;
    db_status_t status;
    while (s->hybrid_phase == 1) {
        if (s->int_groups) {
            unsigned char *entry;
            if (s->hybrid_cursor >= s->int_groups->count) {
                s->hybrid_phase = s->group_cursor ? 2 : 3;
                break;
            }
            entry = s->int_groups->entries + s->hybrid_cursor++ * s->int_groups->stride;
            stored_key = entry;
            stored_value = entry + s->int_groups->offset;
        } else if (!db_map_next(&s->hybrid_map, &s->hybrid_cursor, &stored_key, &stored_value)) {
            s->hybrid_phase = s->group_cursor ? 2 : 3;
            break;
        }
        status = finish_averages(s, (db_value_t *)stored_value);
        if (status != DB_OK) return status;
        s->aggregate_values = (db_value_t *)stored_value;
        status = predicate(s, s->having_predicate, (const db_value_t *)stored_key);
        if (status == DB_ROW) { *keys = (const db_value_t *)stored_key; return DB_ROW; }
        if (status != DB_DONE) return status;
    }
    if (s->hybrid_phase != 2) return DB_DONE;
    status = next_group(s);
    if (status == DB_ROW) *keys = s->group_cursor->keys;
    else if (status == DB_DONE) s->hybrid_phase = 3;
    return status;
}

static void hybrid_close(db_stmt_t *s)
{
    const void *stored_key;
    void *stored_value;
    size_t cursor, i;
    if (!s->hybrid_phase && !s->int_groups) return;
    if (s->int_groups) {
        for (cursor = 0; cursor < s->int_groups->count; cursor++) {
            stored_value = s->int_groups->entries + cursor * s->int_groups->stride + s->int_groups->offset;
            for (i = 0; i < ds_vec_size(&s->aggregates); i++)
                db_value_release(s->db, &((db_value_t *)stored_value)[i]);
        }
        int_groups_free(s);
    }
    if (!s->hybrid_phase) return;
    cursor = 0;
    while (db_map_next(&s->hybrid_map, &cursor, &stored_key, &stored_value))
        for (i = 0; i < ds_vec_size(&s->aggregates); i++)
            db_value_release(s->db, &((db_value_t *)stored_value)[i]);
    db_map_destroy(&s->hybrid_map);
    db_free_text(s->db, &s->hybrid_text);
    s->hybrid_phase = 0;
    s->hashing_groups = 0;
}

/* Grouped output that must be sorted or windowed: every group, in turn. */
static db_status_t hybrid_groups(db_stmt_t *s)
{
    const db_value_t *keys;
    db_status_t status;
    status = hybrid_build(s);
    while (status == DB_OK && (status = hybrid_next(s, &keys)) == DB_ROW)
        status = append_result(s, keys);
    return status == DB_DONE ? DB_OK : status;
}

static db_status_t aggregate_query(db_stmt_t *s)
{
    db_status_t status;
    status = open_aggregate_sets(s);
    if (status == DB_OK) {
        if (!ds_vec_size(&s->groups) || s->null_keys) status = global_group(s);
        else if (!s->sort_memory && !s->group_input && !s->has_ordered) status = hash_groups(s);
        else if (db_hybrid_grouping(s)) status = hybrid_groups(s);
        else {
            status = open_groups(s);
            while (status == DB_OK && (status = next_group(s)) == DB_ROW)
                status = append_result(s, s->group_cursor->keys);
            if (status == DB_DONE) status = DB_OK;
        }
    }
    db_close_groups(s);
    return status;
}

static int order_keys(const void *a, const void *b, db_stmt_t *s)
{
    db_order_t *order;
    size_t i, n;
    int cmp;
    const db_value_t *x, *y;
    order = (db_order_t *)DB_VDATA(&s->order);
    n = DB_VSIZE(&s->order);
    for (i = 0; i < n; i++) {
        x = (const db_value_t *)a + order[i].slot;
        y = (const db_value_t *)b + order[i].slot;
        if (x->type == DB_INTEGER && y->type == DB_INTEGER) {
            if (x->u.basic.integer == y->u.basic.integer) continue;
            cmp = x->u.basic.integer < y->u.basic.integer ? -1 : 1;
            return order[i].descending ? -cmp : cmp;
        }
        cmp = db_compare_values(x, y);
        if (cmp == 0) continue;
        if (x->type == DB_NULL || y->type == DB_NULL)
            return order[i].nulls_first ? cmp : -cmp;
        return order[i].descending ? -cmp : cmp;
    }
    return 0;
}

int db_compare_order(const void *a, const void *b, void *user)
{
    db_stmt_t *s;
    int cmp;
    s = (db_stmt_t *)user;
    cmp = order_keys(a, b, s);
    if (cmp) return cmp;
    /* Ordering keys form a prefix. A full projected-tuple tie breaker
     * makes equal DISTINCT results adjacent even for ORDER BY a subset. */
    return s->sorted_distinct ? tuple_compare((const db_value_t *)a,
        (const db_value_t *)b, s->result_width) : 0;
}

static db_status_t setup_output(db_stmt_t *s)
{
    size_t bytes;
    s->owns_heap_text = s->keep && (((s->sort_memory || s->group_input || s->has_ordered) &&
                                     ds_vec_size(&s->groups)) || s->transient_rows || s->values_query ||
                                    s->has_ordered);
    bytes = s->results.elem_size + (s->owns_heap_text ? sizeof(db_text_block_t *) : 0);
    s->candidate = (db_value_t *)db_alloc(s->db, bytes);
    if (!s->candidate) return db_alloc_error(s->db);
    s->best_pool = NULL;
    s->best_heap = NULL;
    s->best_seq = NULL;
    s->best_count = s->best_room = s->best_next = 0;
    s->best_arrivals = 0;
    s->best_bytes = bytes;
    /* DISTINCT queries have no hidden sort keys, so result_width is the key width. */
    if (s->distinct && !s->sorted_distinct)
        return db_tuple_map(s, &s->output_set, &s->result_width, 0, DB_MAP_ROLE_DISTINCT);
    if (s->distinct && s->sorted_distinct && !s->distinct_filtering) {
        db_status_t status;
        status = db_tuple_map(s, &s->distinct_filter, &s->result_width, 0, DB_MAP_ROLE_DISTINCT);
        if (status != DB_OK) return status;
        s->distinct_filtering = 1;
    }
    return DB_OK;
}

void db_close_distinct_filter(db_stmt_t *s)
{
    if (!s->distinct_filtering) return;
    db_map_destroy(&s->distinct_filter);
    db_free_text(s->db, &s->distinct_text);
    s->distinct_bytes = 0;
    s->distinct_filtering = 0;
}

/* DB_DONE for a row the set has seen. While the set fits half the sort
 * memory, new rows enter it with their text; after that they pass to the
 * sort, which removes their repeats. Rows the set holds never reach the
 * sort twice, and rows it lacks never enter it later. */
static db_status_t filter_distinct(db_stmt_t *s, db_value_t *values)
{
    size_t i, entry, text;
    if (db_map_get(&s->distinct_filter, values)) {
        /* Counted as the sort would count it. */
        s->sort_stats.input_rows++;
        s->sort_stats.duplicates_removed++;
        return DB_DONE;
    }
    if (s->distinct_filtering != 1) return DB_ROW;
    entry = 2 * (s->result_width * sizeof(db_value_t) + 1);
    for (i = 0, text = 0; i < s->result_width; i++)
        if (db_is_string(values[i].type)) text += values[i].u.basic.text.size + sizeof(db_text_block_t);
    if (s->distinct_bytes + entry + text > s->sort_memory / 2) {
        s->distinct_filtering = 2;
        return DB_ROW;
    }
    if (db_hold_text(s->db, values, s->result_width, &s->distinct_text) != DB_OK ||
        !db_map_emplace(&s->distinct_filter, values, NULL))
        return db_alloc_error(s->db);
    s->distinct_bytes += entry + text;
    return DB_ROW;
}

/* A single sort column can reject rows before copying their projections.
 * Restrict projection pushdown to plain columns so evaluation errors in
 * computed expressions retain their original ordering. */
static size_t top_column(db_stmt_t *s)
{
    size_t i;
    db_order_t *order;
    db_program_t *program;
    db_instruction_t *ins;
    db_projection_t *projections;
    if (s->series || !s->keep || !s->table || s->table->disk || s->distinct || s->with_ties ||
        s->windowed || s->key_cursor || s->transient_rows || ds_vec_size(&s->joins) || !ds_vec_size(&s->order) ||
        s->probe_list || s->range_active || s->lookup || s->lower_id || s->upper_id) return DB_NONE;
    projections = (db_projection_t *)ds_vec_data(&s->projections);
    for (i=0; i<ds_vec_size(&s->projections); i++) {
        program = projections[i].program;
        ins = (db_instruction_t *)ds_vec_data(&program->code);
        if (ds_vec_size(&program->code) != 1 || ins->op != OP_COLUMN) return DB_NONE;
    }
    order = (db_order_t *)ds_vec_data(&s->order);
    program = order->program ? order->program : projections[order->slot].program;
    ins = (db_instruction_t *)ds_vec_data(&program->code);
    return ds_vec_size(&program->code)==1 && ins->op==OP_COLUMN ? ins->index : DB_NONE;
}

/* A top-N over one table ordered first by a column: a row whose first key
 * comes after the set's last one cannot enter (nor, with one key, can one
 * that ties it: earlier rows win ties), so the scan compares that cell
 * before anything else, after the WHERE as source_next applies it. */
static db_status_t scan_top_column(db_stmt_t *s, size_t col)
{
    db_order_t *order;
    db_row_slot_t *slots;
    const db_value_t *limit, *v, *row;
    size_t i,n;
    int cmp, more;
    db_status_t status;
    slots = (db_row_slot_t *)ds_vec_data(&s->table->rows);
    n = ds_vec_size(&s->table->rows);
    order = (db_order_t *)ds_vec_data(&s->order);
    more = ds_vec_size(&s->order) > 1;
    limit = NULL;
    for (i=0; i<n; i++) {
        if (!(i & 255) && DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        row = db_row_peek(s->db, s->table, &slots[i], &s->held);
        if (!row) continue;
        if (s->predicate) {
            s->left_id = slots[i].id;
            status = db_test(s, s->predicate, row);
            if (status == DB_DONE) continue;
            if (status != DB_ROW) return status;
        }
        v = row + col;
        if (limit) {
            if (v->type == DB_INTEGER && limit->type == DB_INTEGER) {
                cmp = v->u.basic.integer < limit->u.basic.integer ? -1 : v->u.basic.integer > limit->u.basic.integer;
                if (order->descending) cmp = -cmp;
            } else if (v->type==DB_NULL || limit->type==DB_NULL) {
                cmp = (v->type!=DB_NULL) - (limit->type!=DB_NULL);
                if (!order->nulls_first) cmp = -cmp;
            } else {
                cmp = db_compare_values(v,limit);
                if (order->descending) cmp = -cmp;
            }
            if (cmp > 0 || (cmp == 0 && !more)) { s->sort_stats.input_rows++; continue; }
        }
        s->left_id = slots[i].id;
        status = append_result(s,row);
        if (status != DB_OK) return status;
        if (s->best_count == s->keep)
            limit = (const db_value_t *)heap_worst(s) + order->slot;
    }
    return DB_OK;
}

static db_status_t materialize(db_stmt_t *s)
{
    const db_value_t *row;
    db_status_t status;
    size_t skipped, col;
    int unsorted;
    /* A top-N set left from an earlier run of a kept output starts over. */
    if (s->keep && (s->best_count || s->best_next)) db_close_best(s);
    if (s->values_query) {
        size_t count;
        count = ds_vec_size(&s->programs) / s->result_width;
        for (s->position = 0; s->position < count; s->position++) {
            if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
            db_rewind_text(s);
            status = append_result(s, NULL);
            if (status != DB_OK) return status;
        }
        status = DB_OK;
    } else if (s->grouped) status = aggregate_query(s);
    else if ((col = top_column(s)) != DB_NONE) status = scan_top_column(s,col);
    else {
        while ((status = source_next(s, &row)) == DB_ROW) {
            status = append_result(s, row);
            if (status != DB_OK) return status;
            /* Rows arrive in the order of the leading, unique sort key:
             * none after a full top-N set can enter it. */
            if (s->key_cursor && s->best_count == s->keep && (!s->index_cursor || index_order_settled(s))) break;
        }
        if (status == DB_DONE) status = DB_OK;
    }
    if (status == DB_OK && s->windowed) status = db_window_finish(s);
    if (status != DB_OK) return status;
    db_drop_join_hashes(s);
    if (s->distinct && !s->sorted_distinct) db_map_destroy(&s->output_set);
    /* Rows the filter took whole are already distinct: unordered, unspilled
     * output needs no sort. */
    unsorted = s->distinct_filtering == 1 && !ds_vec_size(&s->order) && !s->spill;
    db_close_distinct_filter(s);
    if (s->keep) {
        sort_best(s);
        for (skipped = 0; skipped < s->offset && s->best_next < s->best_count; skipped++)
            pop_best(s, 0);
    } else if (unsorted) {
        s->sort_stats.method = DB_SORT_MEMORY;
    } else if (s->sorted_distinct || ds_vec_size(&s->order)) {
        status = db_sort_finish(s);
        if (status != DB_OK) return status;
    }
    s->result_position = s->offset;
    s->materialized = 1;
    return DB_OK;
}

/* A result value into its column's vector; a TIMESTAMP WITH TIME ZONE
 * shown as timestamptz_model reads it (db NULL: as it is stored). */
void db_store_vector_value(db_t *db, db_vector_t *vector, size_t pos, const db_value_t *value)
{
    db_value_t shown;
    if (db && value->type == DB_TIMESTAMP_TZ && db->settings[DB_SETTING_TIMESTAMPTZ_MODEL]) {
        shown = db_zone_reading(db, value);
        value = &shown;
    }
    if (vector->type == DB_BIGINT && value->type == DB_INTEGER) {
        /* A count or sum folded as an INTEGER, in its BIGINT column. */
        shown = *value;
        db_widen(&shown, DB_BIGINT);
        value = &shown;
    }
    ((unsigned char *)vector->valid)[pos] = value->type != DB_NULL;
    if (vector->reals) {
        if (value->type != DB_NULL)
            ((double *)vector->reals)[pos] = value->type == DB_DOUBLE ? value->u.real : db_to_double(value);
        return;
    }
    if (db_is_wide(value->type) || db_is_temporal(value->type) || value->type == DB_DOUBLE ||
        db_is_any_interval(value->type)) {
        db_text_t *text;
        text = (db_text_t *)&vector->texts[pos];
        if (text->size == DB_RAW_CELL) {
            /* DB_RAW_VALUES: the value itself, for the library's reader. */
            memcpy((char *)text->data, value, sizeof(*value));
            return;
        }
        if (value->type == DB_INTERVAL && vector->type != DB_INTERVAL) {
            /* A slot of a number's room: as much as fits (not expected). */
            char room[DB_VALUE_TEXT];
            size_t n;
            n = db_pgi_text(value, room);
            if (n > DB_NUMBER_BUFFER - 1) n = DB_NUMBER_BUFFER - 1;
            memcpy((char *)text->data, room, n);
            text->size = n;
            return;
        }
        if (vector->type == DB_BIGINT && value->type != DB_BIGINT) {
            /* Not expected: only as much as a BIGINT's slot holds. */
            char room[DB_VALUE_TEXT];
            size_t n;
            n = db_is_temporal(value->type) ? db_format_temporal(value, room) :
                value->type == DB_DOUBLE ? db_format_double(value->u.real, room) :
                db_is_any_interval(value->type) ? db_format_interval(value, room) : db_format_number(value, room);
            if (n > DB_BIGINT_TEXT - 1) n = DB_BIGINT_TEXT - 1;
            memcpy((char *)text->data, room, n);
            ((char *)text->data)[n] = '\0';
            text->size = n;
            return;
        }
        if (value->type == DB_BIGINT && vector->integers) {
            /* Below 10^18: its long and its digits at once. */
            long n;
            size_t len;
            len = db_bigint_text_long(value, (char *)text->data, &n);
            if (len) {
                text->size = len;
                ((long *)vector->integers)[pos] = n;
                return;
            }
        }
        text->size = db_is_any_interval(value->type) ? db_format_interval(value,(char *)text->data) :
                     db_is_temporal(value->type) ? db_format_temporal(value,(char *)text->data) :
                     value->type == DB_DOUBLE ? db_format_double(value->u.real,(char *)text->data) :
                                                   db_format_number(value,(char *)text->data);
        if (value->type == DB_BIGINT && vector->integers) (void)db_value_long(value, (long *)vector->integers + pos);
    } else if (db_is_string(value->type)) ((db_text_t *)vector->texts)[pos] = value->u.basic.text;
    else if (value->type != DB_NULL) ((long *)vector->integers)[pos] = value->u.basic.integer;
}

/* Keep only the ORDER BY values at the FETCH boundary. Spilled TEXT
 * normally lives for one batch, while a peer group may span many batches. */
static db_status_t remember_tie(db_stmt_t *s, const db_value_t *row)
{
    db_order_t *key;
    db_value_t *cell;
    size_t i;
    s->tie_row = (db_value_t *)db_calloc(s->db, s->result_width, sizeof(*cell));
    if (!s->tie_row) return db_alloc_error(s->db);
    for (i = 0; i < ds_vec_size(&s->order); i++) {
        key = (db_order_t *)ds_vec_at(&s->order, i);
        cell = s->tie_row + key->slot;
        if (cell->type != DB_NULL) continue;
        *cell = row[key->slot];
        if (db_is_string(cell->type)) {
            cell->u.basic.text.data = db_copy(s->db, cell->u.basic.text.data, cell->u.basic.text.size);
            if (!cell->u.basic.text.data) return db_alloc_error(s->db);
        }
    }
    return DB_OK;
}

/* With no output sort or DISTINCT, publish each group directly to the
 * caller. OFFSET counts groups that pass HAVING, including across batches. */
static db_status_t hybrid_build(db_stmt_t *s);
static db_status_t hybrid_next(db_stmt_t *s, const db_value_t **keys);

/* Groups to the batch as hybrid grouping finds them. */
/* A group's output row to the sink, which copies what it keeps. */
static db_status_t sink_group(db_stmt_t *s, const db_value_t *keys)
{
    db_value_t values[DB_MAX_COLUMNS];
    db_status_t status;
    size_t i;
    for (i = 0; i < s->batch.column_count; i++) {
        status = project(s, i, keys, &values[i]);
        if (status != DB_OK) return status;
    }
    status = s->sink(s->sink_user, values);
    if (status == DB_OK) s->emitted++;
    return status;
}

/* A batch owns copies of transient text. Return completed rows early
 * so db_next can release those copies before the next row. */
static int text_batch_full(const db_stmt_t *s)
{
    return s->batch_text && db_memory_room(s->db) < s->db->config.memory_limit / 2;
}

static db_status_t fetch_hybrid_groups(db_stmt_t *s)
{
    const db_value_t *keys;
    db_status_t status;
    db_value_t value;
    size_t i;
    if (!s->hybrid_phase) {
        status = hybrid_build(s);
        if (status != DB_OK) return status;
    }
    while (s->emitted < s->limit && s->batch.row_count < s->batch_capacity) {
        status = hybrid_next(s, &keys);
        if (status == DB_DONE) break;
        if (status != DB_ROW) return status;
        if (s->matched++ < s->offset) continue;
        if (s->sink) {
            status = sink_group(s, keys);
            if (status != DB_OK) return status;
            continue;
        }
        for (i = 0; i < s->batch.column_count; i++) {
            status = project(s, i, keys, &value);
            if (status != DB_OK) return status;
            if (db_is_string(value.type)) {
                status = db_hold_text(s->db, &value, 1, &s->batch_text);
                if (status != DB_OK) return status;
            }
            db_store_vector_value(s->db, &s->vectors[i], s->batch.row_count, &value);
        }
        s->emitted++;
        s->batch.row_count++;
        if (text_batch_full(s)) break;
    }
    return s->batch.row_count ? DB_ROW : DB_DONE;
}

static db_status_t fetch_groups(db_stmt_t *s)
{
    db_status_t status;
    db_value_t value;
    size_t i;
    if (!s->group_cursor) {
        status = open_aggregate_sets(s);
        if (status == DB_OK) status = open_groups(s);
        if (status != DB_OK) return status;
    }
    while (s->emitted < s->limit && s->batch.row_count < s->batch_capacity) {
        status = next_group(s);
        if (status == DB_DONE) break;
        if (status != DB_ROW) return status;
        if (s->matched++ < s->offset) continue;
        if (s->sink) {
            status = sink_group(s, s->group_cursor->keys);
            if (status != DB_OK) return status;
            continue;
        }
        for (i = 0; i < s->batch.column_count; i++) {
            status = project(s, i, s->group_cursor->keys, &value);
            if (status != DB_OK) return status;
            if (db_is_string(value.type)) {
                status = db_hold_text(s->db, &value, 1, &s->batch_text);
                if (status != DB_OK) return status;
            }
            db_store_vector_value(s->db, &s->vectors[i], s->batch.row_count, &value);
        }
        s->emitted++;
        s->batch.row_count++;
        if (text_batch_full(s)) break;
    }
    return s->batch.row_count ? DB_ROW : DB_DONE;
}

/* FETCH FIRST p PERCENT: the smallest count c with 100 c >= p * total,
 * in exact decimal arithmetic. */
static db_status_t percent_limit(db_stmt_t *s, size_t total)
{
    db_value_t p, n, product, hundred, mid_value, scaled;
    char text[64];
    size_t lo, hi, mid;
    db_status_t status;
    p = s->percent->op == OP_PARAM ?
        ((db_parameter_t *)ds_vec_at(&s->parameters, s->percent->index))->value : s->percent->value;
    if (p.type == DB_NULL || !db_is_numeric(p.type))
        return db_fail(s->db, DB_TYPE, s->percent->offset, "FETCH PERCENT requires a number");
    if (p.type == DB_DOUBLE) {
        db_format_double(p.u.real, text);
        status = db_parse_number(s->db, text, strlen(text), 0, DB_DECIMAL, s->percent->offset, &p);
        if (status != DB_OK) return status;
    }
    db_value_clear(&n);
    n.type = DB_INTEGER;
    if (db_numeric_compare(&p, &n) < 0)
        return db_fail(s->db, DB_RANGE, s->percent->offset, "FETCH PERCENT must not be negative");
    sprintf(text, "%lu", (unsigned long)total);
    status = db_parse_number(s->db, text, strlen(text), 0, DB_DECIMAL, s->percent->offset, &n);
    if (status == DB_OK) status = db_numeric_op(s->db, OP_MUL, &p, &n, s->percent->offset, &product);
    if (status == DB_OK) status = db_parse_number(s->db, "100", 3, 0, DB_DECIMAL, 0, &hundred);
    lo = 0;
    hi = total;
    while (status == DB_OK && lo < hi) {
        mid = lo + (hi - lo) / 2;
        sprintf(text, "%lu", (unsigned long)mid);
        status = db_parse_number(s->db, text, strlen(text), 0, DB_DECIMAL, 0, &mid_value);
        if (status == DB_OK) status = db_numeric_op(s->db, OP_MUL, &mid_value, &hundred, 0, &scaled);
        if (status != DB_OK) break;
        if (db_numeric_compare(&scaled, &product) >= 0) hi = mid;
        else lo = mid + 1;
    }
    if (status == DB_OK) s->limit = lo;
    return status;
}

db_status_t db_fetch_select(db_stmt_t *s)
{
    const db_value_t *row;
    db_value_t value;
    size_t i;
    db_status_t status;
    db_sort_release_batch(s);
    if (!s->limit || s->ties_done || (!s->with_ties && s->emitted >= s->limit)) return DB_DONE;
    if (s->existence_only && !s->grouped && !s->distinct && !s->values_query && !s->windowed) {
        /* Neither projection nor ordering affects whether a row survives
         * OFFSET. The private EXISTS consumer only checks DB_ROW. */
        do {
            status = source_next(s, &row);
            if (status != DB_ROW) return status;
        } while (s->matched++ < s->offset);
        s->batch.row_count = 1;
        return DB_ROW;
    }
    if ((s->sort_memory || s->group_input || s->has_ordered) && ds_vec_size(&s->groups) && !s->distinct &&
        !ds_vec_size(&s->order) && !s->windowed && !s->null_keys)
        return db_hybrid_grouping(s) ? fetch_hybrid_groups(s) : fetch_groups(s);
    if (!s->candidate && !s->order_done && (s->distinct || ds_vec_size(&s->order) || s->windowed)) {
        status = setup_output(s);
        if (status != DB_OK) return status;
    }
    if (!s->materialized && !s->order_done &&
        (s->grouped || s->sorted_distinct || ds_vec_size(&s->order) || s->windowed)) {
        status = materialize(s);
        if (status != DB_OK) return status;
        if (s->percent) {
            status = percent_limit(s, s->sort_stats.input_rows - s->sort_stats.duplicates_removed);
            if (status != DB_OK) return status;
            if (!s->limit) return DB_DONE;
        }
    }
    /* A single-row statement's vectors hold one row (a key probe that fell
     * back to a scan reads through them). */
    while ((s->with_ties || s->emitted < s->limit) && s->batch.row_count < s->batch_capacity &&
           s->batch.row_count < s->vector_capacity) {
        if (s->materialized) {
            if (s->keep) {
                if (s->best_next >= s->best_count) break;
                pop_best(s, 1);
                row = s->candidate;
            } else if (s->spill) {
                status = db_sort_read(s);
                if (status == DB_DONE) break;
                if (status != DB_ROW) return status;
                row = s->candidate;
            } else {
                if (s->result_position >= ds_vec_size(&s->results)) break;
                row = (const db_value_t *)ds_vec_at(&s->results, s->result_position++);
            }
            if (s->tie_row && order_keys(row, s->tie_row, s)) { s->ties_done = 1; break; }
            if (s->lock_running && s->lock_slot) {
                status = lock_emitted(s, row);
                if (status == DB_DONE) continue;
                if (status != DB_OK) return status;
            }
            if (s->with_ties && s->emitted == s->limit - 1) {
                status = remember_tie(s, row);
                if (status != DB_OK) return status;
            }
            if (s->sink) {
                status = s->sink(s->sink_user, row);
                if (status != DB_OK) return status;
                s->emitted++;
                continue;
            }
            for (i = 0; i < s->batch.column_count; i++)
                db_store_vector_value(s->db, &s->vectors[i], s->batch.row_count, &row[i]);
        } else {
            status = source_next(s, &row);
            if (status == DB_DONE) break;
            if (status != DB_ROW) return status;
            if (s->order_done) {
                /* The top-N the key order makes: counted as the heap counts. */
                s->sort_stats.method = DB_SORT_TOP_N;
                s->sort_stats.input_rows++;
            }
            if (s->sink && !s->distinct && !s->offset && !s->with_ties) {
                db_value_t values[DB_MAX_COLUMNS];
                for (i = 0; i < s->batch.column_count; i++) {
                    status = project(s, i, row, &values[i]);
                    if (status != DB_OK) return status;
                }
                status = s->sink(s->sink_user, values);
                if (status != DB_OK) return status;
                /* The sink copied the row: its computed text can go, as
                 * fetch_batch lets it go between batches without joins. */
                if (!ds_vec_size(&s->joins)) db_rewind_text(s);
                s->emitted++;
                if (s->emitted >= s->limit) break;
                continue;
            }
            if (s->distinct) {
                status = project_list(s, row, s->candidate, DB_NONE);
                if (status != DB_OK) return status;
                status = admit(s, &s->output_set, s->candidate);
                if (status == DB_DONE) continue;
                if (status != DB_ROW) return status;
            }
            if (s->matched++ < s->offset) continue;
            if (s->lock_running) {
                status = lock_emitted(s, NULL);
                if (status == DB_DONE) {
                    s->matched--;
                    continue;
                }
                if (status != DB_OK) return status;
            }
            if (s->with_ties && s->id_order && s->emitted == s->limit - 1)
                s->limit_left_id = s->left_id;
            for (i = 0; i < s->batch.column_count; i++) {
                if (s->distinct) value = s->candidate[i];
                else {
                    status = project(s, i, row, &value);
                    if (status != DB_OK) return status;
                }
                if (s->transient_rows && db_is_string(value.type) && !s->hash_view) {
                    status = db_hold_text(s->db, &value, 1, &s->batch_text);
                    if (status != DB_OK) return status;
                }
                db_store_vector_value(s->db, &s->vectors[i], s->batch.row_count, &value);
            }
        }
        s->emitted++;
        s->batch.row_count++;
        if (text_batch_full(s)) break;
    }
    return s->batch.row_count ? DB_ROW : DB_DONE;
}
