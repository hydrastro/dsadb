/* Rows that leave memory: the tables' side of the buffer pool.
 *
 * With a buffer pool (buffer_pool_size), a database holds no more rows in
 * memory than its memory_limit allows. When memory passes
 * row_eviction_threshold percent of the limit at a safe point, rows leave
 * for the heap (heap.c) until memory is back under row_eviction_target
 * percent. An evicted row's slot holds a handle in place of the row:
 * an odd value with the top bit set, so that reading through it faults at
 * once instead of reading garbage. Its keys stay where they were (the
 * primary-key map, the UNIQUE maps, the indexes' hash chains and ordered
 * views), so lookups still find it; a hole is still NULL.
 *
 * Reading a row (db_row_get) brings an evicted one back: its record is
 * read through the pager, decoded, put in the slot again and freed from
 * the heap; it stays until a later safe point evicts it again. A scan that
 * keeps nothing past the next row reads one with db_row_peek instead: the
 * row is decoded into the scan's holder, valid until the holder's next
 * row, and stays evicted. Statements over tables that may evict are
 * planned with transient rows (plan.c), the way a paged table's are, so
 * what they keep they copy.
 *
 * Safe points are moments nothing points into a row of a table: the start
 * of a top-level statement with no read cursor open, and between the
 * records of a store being opened. Rows a transaction's journal names
 * stay: those the open transaction or a parked one wrote, and those the
 * commits a snapshot still reads wrote (concurrency.c moves them in and
 * out of their slots), as do whole tables whose schema such a journal
 * changes. A transaction's own changes must therefore fit in memory.
 *
 * Which rows go is a clock per table: a row brought back or looked up by
 * key is marked, and the hand passing a marked row clears its mark
 * instead of evicting it, so rows read by key stay longer than rows a scan
 * passed. Tables are swept in turn, each a share at a time.
 *
 * The UNIQUE maps keep their keys' cells as the row had them, strings
 * included (unique.c). A string cell of a UNIQUE key therefore stays
 * allocated while its row is evicted: the record keeps a pointer to it,
 * and the row brought back takes it again. Everything else of the row is
 * freed.
 *
 * Record: the table's layout version (u32), the count of kept strings
 * (u8), for each its column (u16) and its pointer, then the cells as a
 * snapshot writes them (snapshot.c, db_row_encode).
 *
 * DSADB_EVICT_TORTURE=1 in the environment gives every database a buffer
 * pool and evicts every row it may at every safe point, so that the test
 * suites run every read path through evicted rows. */
#include "internal.h"

#include <stdlib.h>
#include <string.h>

#define CLOCK_SHARE 4096                 /* Slots a table's hand passes per turn. */
#define SPAN_TABLE_EDITS 4096            /* More edits of one table in a journal: the whole table stays. */

struct db_table_cache {
    unsigned char *marks;                /* A bit per slot: brought back or read by key since the hand passed. */
    size_t covered;                      /* Slots the bits cover. */
    size_t hand;
    size_t evicted;
};

typedef struct span {
    const db_table_t *table;
    size_t first, end;
} span_t;

/* A row standing in for one that could not be brought back: the statement
 * fails (db_row_fault_check) before anything it computed is used. */
static db_value_t null_row[DB_MAX_COLUMNS];

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] | (unsigned long)p[1] << 8 | (unsigned long)p[2] << 16 |
           (unsigned long)p[3] << 24;
}

static void put32(unsigned char *p, unsigned long n)
{
    p[0] = (unsigned char)(n & 255);
    p[1] = (unsigned char)(n >> 8 & 255);
    p[2] = (unsigned char)(n >> 16 & 255);
    p[3] = (unsigned char)(n >> 24 & 255);
}

/* What a record's cells depend on: the columns' types and their sizes.
 * Constraints, defaults and names come and go without it changing; the
 * statements that change it rebuild every row, evicted ones brought back
 * first (catalog.c). */
static unsigned long layout_mark(const db_table_t *t)
{
    unsigned long h;
    size_t i;
    const db_column_t *c;
    h = 2166136261UL;
    h = ((h ^ (unsigned long)ds_vec_size(&t->columns)) * 16777619UL) & 0xFFFFFFFFUL;
    for (i = 0; i < ds_vec_size(&t->columns); i++) {
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        h = ((h ^ (unsigned long)c->type) * 16777619UL) & 0xFFFFFFFFUL;
        h = ((h ^ (unsigned long)c->char_limit) * 16777619UL) & 0xFFFFFFFFUL;
        h = ((h ^ (unsigned long)c->cardinality) * 16777619UL) & 0xFFFFFFFFUL;
        h = ((h ^ (unsigned long)(c->fixed_char | c->smallint << 1)) * 16777619UL) & 0xFFFFFFFFUL;
        h = ((h ^ (unsigned long)(c->precision | c->scale << 8)) * 16777619UL) & 0xFFFFFFFFUL;
    }
    return h;
}

int db_cache_torture(void)
{
    static int known = -1;
    const char *v;
    if (known < 0) {
        v = getenv("DSADB_EVICT_TORTURE");
        known = v && *v && strcmp(v, "0") != 0;
    }
    return known;
}

int db_table_evictable(const db_t *db, const db_table_t *t)
{
    return db->buffer_pool_size && t && !t->info && !t->temporary && !t->view_text && !t->sequence && !t->disk &&
           !t->rows_in_blocks && !t->detached && t->name && t->name[0] != '.' && ds_vec_size(&t->columns) &&
           ds_vec_size(&t->columns) <= DB_MAX_COLUMNS;
}

/* The heap, opened the first time a row leaves. */
static db_status_t heap_ready(db_t *db)
{
    if (db->heap) return DB_OK;
    db->heap_policy = db_setting_global(db, DB_SETTING_BUFFER_REPLACEMENT);
    return db_heap_open(db, db->heap_directory ? db->heap_directory : db->temp_directory, db->buffer_pool_size,
                        (int)db->heap_policy, &db->heap);
}

static struct db_table_cache *cache_of(db_t *db, db_table_t *t)
{
    if (!t->cache) t->cache = (struct db_table_cache *)db_calloc(db, 1, sizeof(*t->cache));
    return t->cache;
}

/* Marks for every slot; slots added since are marked (new rows are hot). */
static int cover(db_t *db, struct db_table_cache *c, size_t slots)
{
    size_t bytes, old, i;
    unsigned char *grown;
    if (slots <= c->covered) return 1;
    bytes = (slots + 7) / 8;
    old = (c->covered + 7) / 8;
    if (bytes > old) {
        grown = (unsigned char *)db_alloc(db, bytes + bytes / 2 + 8);
        if (!grown) return 0;
        if (old) memcpy(grown, c->marks, old);
        memset(grown + old, 0xFF, bytes + bytes / 2 + 8 - old);
        db_free(db, c->marks);
        c->marks = grown;
    }
    for (i = c->covered; i < slots && (i & 7); i++) c->marks[i >> 3] |= (unsigned char)(1u << (i & 7));
    c->covered = slots;
    return 1;
}

void db_row_mark(db_table_t *t, size_t position)
{
    struct db_table_cache *c;
    c = t->cache;
    if (c && position < c->covered) c->marks[position >> 3] |= (unsigned char)(1u << (position & 7));
}

/* Columns whose strings a UNIQUE map shares with the row. */
static size_t kept_columns(const db_table_t *t, size_t *out)
{
    size_t i, j, k, n;
    const db_unique_t *u;
    const db_column_t *col;
    n = 0;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        for (j = 0; j < u->count; j++) {
            col = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, u->columns[j]);
            if (!db_is_string(col->type)) continue;
            for (k = 0; k < n && out[k] != u->columns[j]; k++) continue;
            if (k == n && n < DB_MAX_COLUMNS) out[n++] = u->columns[j];
        }
    }
    return n;
}

static db_status_t evict_row(db_t *db, db_table_t *t, struct db_table_cache *c, size_t position,
                             const size_t *kept, size_t nkept)
{
    db_row_slot_t *slot;
    db_value_t *row;
    unsigned char header[5 + DB_MAX_COLUMNS * (2 + sizeof(char *))];
    size_t i, n, width, at;
    unsigned long id;
    db_status_t status;
    /* The heap opens with the first row that leaves. */
    status = heap_ready(db);
    if (status != DB_OK) return status;
    slot = db_slot(t, position);
    row = slot->stored;
    width = ds_vec_size(&t->columns);
    put32(header, layout_mark(t));
    at = 5;
    for (n = i = 0; i < nkept; i++) {
        if (!db_is_string(row[kept[i]].type)) continue;
        header[at] = (unsigned char)(kept[i] & 255);
        header[at + 1] = (unsigned char)(kept[i] >> 8);
        memcpy(header + at + 2, &row[kept[i]].u.basic.text.data, sizeof(char *));
        at += 2 + sizeof(char *);
        n++;
    }
    header[4] = (unsigned char)n;
    ds_vec_clear(&db->cache_bytes);
    if (ds_vec_append(&db->cache_bytes, header, at) != DS_OK) return db_alloc_error(db);
    status = db_row_encode(db, t, row, &db->cache_bytes);
    if (status == DB_OK)
        status = db_heap_put(db, db->heap, (const unsigned char *)ds_vec_data(&db->cache_bytes),
                             ds_vec_size(&db->cache_bytes), &id);
    if (status != DB_OK) return status;
    /* The kept strings stay allocated: the record owns them now. */
    for (i = 0; i < nkept; i++)
        if (db_is_string(row[kept[i]].type)) db_value_clear(&row[kept[i]]);
    db_row_destroy(db, row, width);
    slot->stored = db_make_handle(id);
    c->evicted++;
    db->rows_evicted++;
    return DB_OK;
}

/* The record of a handle: its cells into a new row; install: the kept
 * strings are the row's again (the slot takes it), otherwise the row has
 * copies of its own. */
static db_status_t load(db_t *db, db_table_t *t, const db_value_t *handle, int install, db_value_t **out)
{
    const unsigned char *p;
    size_t size, n, i, at;
    db_value_t *row;
    db_status_t status;
    unsigned long hits, reads;
    *out = NULL;
    if (!db->heap) return db_fail(db, DB_CORRUPT, 0, "buffer pool: evicted row without a heap");
    hits = db->heap_hits_seen;
    reads = db->heap_reads_seen;
    status = db_heap_get(db, db->heap, db_handle_id(handle), &db->cache_bytes);
    if (status != DB_OK) return status;
    db_heap_counts(db->heap, &db->heap_hits_seen, &db->heap_reads_seen);
    t->stat_heap_hit += db->heap_hits_seen - hits;
    t->stat_heap_read += db->heap_reads_seen - reads;
    p = (const unsigned char *)ds_vec_data(&db->cache_bytes);
    size = ds_vec_size(&db->cache_bytes);
    if (size < 5 || get32(p) != layout_mark(t))
        return db_fail(db, DB_CORRUPT, 0, "buffer pool: an evicted row's layout changed");
    n = p[4];
    at = 5 + n * (2 + sizeof(char *));
    if (at > size) return db_fail(db, DB_CORRUPT, 0, "buffer pool: invalid evicted row");
    status = db_row_decode(db, t, p + at, size - at, &row);
    if (status != DB_OK) return status;
    if (install) {
        for (i = 0; i < n; i++) {
            size_t column;
            char *kept;
            column = (size_t)p[5 + i * (2 + sizeof(char *))] | (size_t)p[6 + i * (2 + sizeof(char *))] << 8;
            memcpy(&kept, p + 7 + i * (2 + sizeof(char *)), sizeof(char *));
            if (column >= ds_vec_size(&t->columns) || !db_is_string(row[column].type)) {
                db_row_destroy(db, row, ds_vec_size(&t->columns));
                return db_fail(db, DB_CORRUPT, 0, "buffer pool: invalid evicted row");
            }
            db_free(db, (void *)row[column].u.basic.text.data);
            row[column].u.basic.text.data = kept;
        }
    }
    *out = row;
    return DB_OK;
}

static void note_fault(db_t *db)
{
    if (db->row_fault != DB_OK) return;
    db->row_fault = db->error.code != DB_OK ? db->error.code : DB_ERROR;
    db->row_fault_error = db->error;
}

/* Bring an evicted row back into its slot. */
db_status_t db_row_load(db_t *db, db_table_t *t, db_row_slot_t *slot, db_value_t **out)
{
    db_value_t *row;
    db_status_t status;
    if (!db_row_is_handle(slot->stored)) {
        *out = slot->stored;
        return DB_OK;
    }
    status = load(db, t, slot->stored, 1, &row);
    if (status != DB_OK) {
        *out = NULL;
        return status;
    }
    /* The record goes; a failure to free it only loses its room. */
    if (db_heap_free(db, db->heap, db_handle_id(slot->stored)) != DB_OK) db_clear_error(db);
    slot->stored = row;
    if (t->cache) {
        const db_row_slot_t *base;
        base = (const db_row_slot_t *)ds_vec_data(&t->rows);
        if (t->cache->evicted) t->cache->evicted--;
        if (base && slot >= base && slot < base + ds_vec_size(&t->rows)) db_row_mark(t, (size_t)(slot - base));
    }
    db->rows_faulted++;
    *out = row;
    return DB_OK;
}

db_value_t *db_row_fault(db_t *db, db_table_t *t, db_row_slot_t *slot)
{
    db_value_t *row;
    db_error_t saved;
    saved = db->error;
    if (db_row_load(db, t, slot, &row) == DB_OK) return row;
    note_fault(db);
    db->error = saved;
    return null_row;
}

const db_value_t *db_row_transient(db_t *db, db_table_t *t, const db_row_slot_t *slot, db_row_holder_t *holder)
{
    db_value_t *row;
    db_error_t saved;
    if (!db_row_is_handle(slot->stored)) return slot->stored;
    db_row_holder_release(db, holder);
    saved = db->error;
    if (load(db, t, slot->stored, 0, &row) != DB_OK) {
        note_fault(db);
        db->error = saved;
        return null_row;
    }
    db->rows_peeked++;
    holder->row = row;
    holder->width = ds_vec_size(&t->columns);
    return row;
}

void db_row_holder_release(db_t *db, db_row_holder_t *holder)
{
    if (!holder->row) return;
    db_row_destroy(db, holder->row, holder->width);
    holder->row = NULL;
    holder->width = 0;
}

/* A failed bring-back this statement: its error, which the statement
 * returns. */
db_status_t db_row_fault_check(db_t *db)
{
    db_status_t status;
    if (db->row_fault == DB_OK) return DB_OK;
    status = db->row_fault;
    db->error = db->row_fault_error;
    db->row_fault = DB_OK;
    return status;
}

/* A handle whose row is gone for good: its kept strings and its record. */
static void forget(db_t *db, db_table_t *t, const db_value_t *handle)
{
    size_t kept[DB_MAX_COLUMNS];
    db_error_t saved;
    saved = db->error;
    if (!db->heap) return;
    if (kept_columns(t, kept)) {
        db_value_t *row;
        /* The record names the kept strings: bring it back to free them. */
        if (load(db, t, handle, 1, &row) == DB_OK) db_row_destroy(db, row, ds_vec_size(&t->columns));
    }
    (void)db_heap_free(db, db->heap, db_handle_id(handle));
    if (t->cache && t->cache->evicted) t->cache->evicted--;
    db->error = saved;
}

void db_row_drop(db_t *db, db_table_t *t, db_value_t *stored)
{
    if (!stored) return;
    if (db_row_is_handle(stored)) forget(db, t, stored);
    else db_row_destroy(db, stored, ds_vec_size(&t->columns));
}

/* Every handle of a table whose rows go (DROP, the handle closing): and
 * its clock. */
void db_cache_drop_table(db_t *db, db_table_t *t)
{
    size_t i;
    db_row_slot_t *slot;
    if (t->cache && t->cache->evicted) {
        for (i = 0; i < ds_vec_size(&t->rows) && t->cache->evicted; i++) {
            slot = db_slot(t, i);
            if (db_row_is_handle(slot->stored)) {
                forget(db, t, slot->stored);
                slot->stored = NULL;
            }
        }
    }
    db_cache_reset(db, t);
}

/* Positions changed (VACUUM packed the slots, TRUNCATE swapped them): the
 * clock starts over; the count of evicted rows is taken again. */
void db_cache_reset(db_t *db, db_table_t *t)
{
    size_t i, n;
    if (!t->cache) return;
    db_free(db, t->cache->marks);
    for (n = i = 0; i < ds_vec_size(&t->rows); i++) n += db_row_is_handle(db_slot(t, i)->stored);
    if (!n) {
        db_free(db, t->cache);
        t->cache = NULL;
        return;
    }
    memset(t->cache, 0, sizeof(*t->cache));
    t->cache->evicted = n;
}

size_t db_cache_evicted(const db_table_t *t)
{
    return t->cache ? t->cache->evicted : 0;
}

/* ---- Safe points -------------------------------------------------------- */

static int span_compare(const void *a, const void *b)
{
    const span_t *x, *y;
    x = (const span_t *)a;
    y = (const span_t *)b;
    if (x->table != y->table) return (size_t)x->table < (size_t)y->table ? -1 : 1;
    return x->first < y->first ? -1 : x->first > y->first;
}

static int add_span(ds_vec_t *spans, const db_table_t *t, size_t first, size_t end)
{
    span_t s;
    s.table = t;
    s.first = first;
    s.end = end;
    return ds_vec_push(spans, &s) == DS_OK;
}

/* The rows a journal names stay, its schema changes' tables whole. */
static int journal_spans(ds_vec_t *spans, const ds_vec_t *journal)
{
    size_t i, j;
    const db_change_t *e;
    for (i = 0; i < ds_vec_size(journal); i++) {
        e = (const db_change_t *)ds_vec_at((ds_vec_t *)journal, i);
        if (!e->table) continue;
        if (e->kind == ST_INSERT && !e->shape) {
            if (!add_span(spans, e->table, e->first, e->first + e->count)) return 0;
        } else if ((e->kind == ST_UPDATE || e->kind == ST_DELETE) && !e->shape &&
                   ds_vec_size(&e->items) <= SPAN_TABLE_EDITS) {
            for (j = 0; j < ds_vec_size(&e->items); j++) {
                size_t p;
                p = ((const db_edit_t *)ds_vec_at((ds_vec_t *)&e->items, j))->position;
                if (!add_span(spans, e->table, p, p + 1)) return 0;
            }
        } else if (!add_span(spans, e->table, 0, DB_NONE)) return 0;
    }
    return 1;
}

/* Sorted spans merged where they overlap, so each table's are disjoint. */
static size_t merge_spans(span_t *s, size_t n)
{
    size_t i, k;
    if (!n) return 0;
    for (k = 0, i = 1; i < n; i++) {
        if (s[i].table == s[k].table && s[i].first <= s[k].end) {
            if (s[i].end > s[k].end) s[k].end = s[i].end;
        } else s[++k] = s[i];
    }
    return k + 1;
}

/* t's spans: [*lo, *hi). */
static void table_spans(const span_t *s, size_t n, const db_table_t *t, size_t *lo, size_t *hi)
{
    size_t a, b, mid;
    a = 0;
    b = n;
    while (a < b) {
        mid = a + (b - a) / 2;
        if ((size_t)s[mid].table < (size_t)t) a = mid + 1;
        else b = mid;
    }
    *lo = a;
    for (b = a; b < n && s[b].table == t; b++) continue;
    *hi = b;
}

static int spared(const span_t *spans, size_t lo, size_t hi, size_t position)
{
    size_t a, b, mid;
    a = lo;
    b = hi;
    while (a < b) {
        mid = a + (b - a) / 2;
        if (spans[mid].first <= position) a = mid + 1;
        else b = mid;
    }
    return a > lo && spans[a - 1].end > position;
}

/* One table's share of a sweep. */
static db_status_t sweep(db_t *db, db_table_t *t, const span_t *spans, size_t lo, size_t hi, size_t goal,
                         size_t share, int strict)
{
    struct db_table_cache *c;
    size_t n, steps, position, kept[DB_MAX_COLUMNS], nkept;
    db_row_slot_t *slot;
    db_status_t status;
    n = ds_vec_size(&t->rows);
    if (!n) return DB_OK;
    c = cache_of(db, t);
    if (!c || !cover(db, c, n)) return db_alloc_error(db);
    nkept = kept_columns(t, kept);
    if (nkept > 255) return DB_OK;
    for (steps = 0; steps < share && db->used > goal; steps++) {
        position = c->hand < n ? c->hand : 0;
        c->hand = position + 1 < n ? position + 1 : 0;
        slot = db_slot(t, position);
        if (!slot->stored || db_row_is_handle(slot->stored)) continue;
        if (lo < hi && spared(spans, lo, hi, position)) continue;
        if (strict && (c->marks[position >> 3] & (1u << (position & 7)))) {
            c->marks[position >> 3] &= (unsigned char)~(1u << (position & 7));
            continue;
        }
        status = evict_row(db, t, c, position, kept, nkept);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t evict_pass(db_t *db, size_t goal)
{
    ds_vec_t spans, tables, progress;
    size_t cursor, i, k, round, lo, hi, n, nspans, rows, share;
    const void *key;
    void *value;
    db_status_t status;
    int active;
    span_t *sp;
    status = DB_OK;
    ds_vec_init(&spans, sizeof(span_t), &db->context);
    ds_vec_init(&tables, sizeof(db_table_t *), &db->context);
    ds_vec_init(&progress, sizeof(size_t), &db->context);
    if (!journal_spans(&spans, &db->journal)) status = db_alloc_error(db);
    for (i = 0; status == DB_OK && i < ds_vec_size(&db->parked_owners); i++) {
        db_session_t *s;
        s = *(db_session_t **)ds_vec_at(&db->parked_owners, i);
        if (!journal_spans(&spans, db_session_journal(s))) status = db_alloc_error(db);
    }
    if (status == DB_OK && !db_history_spans(db, &spans, journal_spans)) status = db_alloc_error(db);
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &value))
        if (db_table_evictable(db, *(db_table_t **)value) && ds_vec_push(&tables, value) != DS_OK)
            status = db_alloc_error(db);
    n = ds_vec_size(&tables);
    if (status == DB_OK && ds_vec_resize(&progress, n, NULL) != DS_OK) status = db_alloc_error(db);
    nspans = ds_vec_size(&spans);
    sp = (span_t *)ds_vec_data(&spans);
    if (status == DB_OK && nspans > 1) {
        qsort(sp, nspans, sizeof(span_t), span_compare);
        nspans = merge_spans(sp, nspans);
    }
    /* Marked rows are spared the first time round; then any. Each table's
     * hand goes round once a round, a share at a time, the tables in turn. */
    for (round = 0; status == DB_OK && n && round < 2 && db->used > goal; round++) {
        for (i = 0; i < n; i++) *(size_t *)ds_vec_at(&progress, i) = 0;
        do {
            active = 0;
            for (k = 0; status == DB_OK && k < n && db->used > goal; k++) {
                db_table_t *t;
                size_t *done;
                i = (db->evict_cursor + k) % n;
                t = *(db_table_t **)ds_vec_at(&tables, i);
                done = (size_t *)ds_vec_at(&progress, i);
                rows = ds_vec_size(&t->rows);
                if (*done >= rows) continue;
                table_spans(sp, nspans, t, &lo, &hi);
                if (lo < hi && sp[lo].first == 0 && sp[lo].end == DB_NONE) {
                    *done = rows;
                    continue;
                }
                share = rows - *done < CLOCK_SHARE ? rows - *done : CLOCK_SHARE;
                status = sweep(db, t, sp, lo, hi, goal, share, round == 0 && !db_cache_torture());
                *done += share;
                active = 1;
            }
        } while (status == DB_OK && active && db->used > goal);
        db->evict_cursor++;
    }
    ds_vec_destroy(&spans);
    ds_vec_destroy(&tables);
    ds_vec_destroy(&progress);
    db->evict_passes++;
    return status;
}

/* At a safe point: rows leave while memory is past the threshold. Nothing
 * of the statement about to run changes: an eviction that fails leaves
 * the rows it could not write where they are. */
void db_cache_maintain(db_t *db)
{
    size_t high, low, grown, need;
    db_error_t saved;
    db_status_t allocation;
    if (!db->buffer_pool_size || db->readers || db->execute_depth || db->evicting) return;
    /* The pool's frames are taken at the first safe point, as a server's
     * shared buffers are at its start: never later, when memory is short. */
    if (!db->heap) {
        saved = db->error;
        allocation = db->allocation_error;
        if (heap_ready(db) != DB_OK) db->evict_failures++;
        db->error = saved;
        db->allocation_error = allocation;
        if (!db->heap) return;
    }
    /* SET buffer_replacement: the pool's frames under the new policy. */
    if (db->heap && db->heap_policy != db_setting_global(db, DB_SETTING_BUFFER_REPLACEMENT)) {
        saved = db->error;
        if (db_heap_set_policy(db, db->heap, (int)db_setting_global(db, DB_SETTING_BUFFER_REPLACEMENT)) == DB_OK)
            db->heap_policy = db_setting_global(db, DB_SETTING_BUFFER_REPLACEMENT);
        db->error = saved;
    }
    /* Rows leave only here, between statements, so a statement's own
     * growth must fit under the limit: the largest a recent statement
     * added at its peak (decaying by an eighth a statement) is kept free
     * too, as a load in batches needs. */
    grown = db->cache_start && db->cache_peak > db->cache_start ? db->cache_peak - db->cache_start : 0;
    db->statement_growth -= db->statement_growth / 8;
    if (grown > db->statement_growth) db->statement_growth = grown;
    need = db->statement_growth;
    if (need > db->config.memory_limit / 2) need = db->config.memory_limit / 2;
    if (db_cache_torture()) high = low = need = 0;
    else {
        high = db->config.memory_limit / 100 * (size_t)db->settings[DB_SETTING_EVICTION_THRESHOLD];
        low = db->config.memory_limit / 100 * (size_t)db->settings[DB_SETTING_EVICTION_TARGET];
        if (high > need && low > high - need) low = high - need;
    }
    if (db->used + need <= high || db->used <= low) { db->cache_start = db->cache_peak = db->used; return; }
    /* What stays resident (keys, the rows transactions name) may already
     * pass the threshold: a pass that could not go below it is tried again
     * only once memory has grown by a sixteenth of the limit since. */
    if (!db_cache_torture() && db->evict_floor && db->used < db->evict_floor + db->config.memory_limit / 16) {
        db->cache_start = db->cache_peak = db->used;
        return;
    }
    saved = db->error;
    allocation = db->allocation_error;
    db->evicting = 1;
    if (evict_pass(db, low) != DB_OK) db->evict_failures++;
    db->evicting = 0;
    db->evict_floor = db->used > low ? db->used : 0;
    db->error = saved;
    db->allocation_error = allocation;
    db->cache_start = db->cache_peak = db->used;
}

void db_cache_close(db_t *db)
{
    db_heap_close(db, db->heap);
    db->heap = NULL;
    ds_vec_destroy(&db->cache_bytes);
}

void db_cache_init(db_t *db)
{
    ds_vec_init(&db->cache_bytes, 1, &db->context);
}
