/* Indexed, immutable snapshot. The same file holds its manifest, the
 * normal DSDB stream and a DSA paged B+ tree. Only the finished file
 * is published (snapshot_file.c). Each pager has its own page numbers. */
#define _POSIX_C_SOURCE 200809L
#include "snapshot.h"
#include "cipher.h"
#include <dsa/structures/paged_btree.h>
#include <dsa/structures/posix_store.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_U32 4294967295UL
#define TREE_BYTES (DB_PAGE_BYTES - 16)
/* An entry's six words: 32 bits each, or with 64-bit keys three of 32
 * bits and three of 64 (the words that can hold a key: 3 to 5). */
#define VALUE32_BYTES 24
#define VALUE64_BYTES 36
/* A header's version less one is a set of bits: postings (2), wide keys
 * (3 and 4: tables keyed by BIGINT indexed too, when every key fits the
 * 32-bit key suffix, snapshot.c indexed_table), typed postings (6 and
 * 8: postings on BIGINT, DATE, TIMESTAMP, DOUBLE, TEXT and BINARY
 * columns, snapshot.c posting_kind, and on the first column of a
 * composite key), which need postings, 64-bit keys (9 to 16: every
 * BIGINT-keyed table indexed, whatever its keys, snapshot.c key64_run;
 * entries of 64-bit words), lexeme postings (17 to 32: a text index's
 * tsvectors posted by lexeme, snapshot.c lexeme_column), which need
 * typed postings, and posting lists (33 to 64: a key's postings in a
 * stripe packed in one list, snapshot.c flush_postings), which need
 * postings. */
#define INDEX_VERSION 1
#define POSTING_BIT 1UL
#define WIDE_BIT 2UL
#define TYPED_BIT 4UL
#define KEY64_BIT 8UL
#define LEXEME_BIT 16UL
#define LIST_BIT 32UL
#define LAST_VERSION (1 + (POSTING_BIT | WIDE_BIT | TYPED_BIT | KEY64_BIT | LEXEME_BIT | LIST_BIT))
/* A posting list page: the next one's number plus one (0 for none), then
 * this many bytes of the lists, which run on into the next page. */
#define LIST_BYTES (TREE_BYTES - 4)

struct db_isnap {
    db_t *db;
    ds_page_store_t file, data, index;
    ds_pager_t pager;
    ds_pbtree_t tree;
    unsigned long pages, capacity, index_pages;
    int writing, ready, secondary, wide, typed, key64, retry_key64, lexemes, lists;
    /* While writing posting lists: the page they go on, pinned while open
     * (list_data), and its bytes used. */
    unsigned long list_page;
    size_t list_used;
    unsigned char *list_data;
    int list_started;
    /* While writing: namespaces in use from 0 up, and the next one handed
     * out from the top for a 64-bit key's group (db_isnap_subspace). */
    unsigned long space_top, next_sub;
    db_indexed_stats_t stats;
    db_live_index_stats_t live;
    unsigned long last_used;
};

int db_isnap_secondary(const db_isnap_t *x)
{
    return x->secondary;
}

int db_isnap_wide(const db_isnap_t *x)
{
    return x->wide;
}

/* A table keyed by BIGINT is written: a writer's index without 64-bit
 * keys takes the wide layout (versions 3 and 4) when paged_bigint_keys
 * is fit. */
void db_isnap_need_wide(db_isnap_t *x)
{
    if (x->writing && !x->key64 && x->db->settings[DB_SETTING_PAGED_BIGINT_KEYS] == BIGINT_KEYS_FIT) x->wide = 1;
}

int db_isnap_key64(const db_isnap_t *x)
{
    return x && x->key64;
}

/* A rebuild met a table keyed by BIGINT in an index built without 64-bit
 * keys: with paged_bigint_keys on it starts over with them. */
int db_isnap_need_key64(db_isnap_t *x)
{
    if (!x->writing || x->key64 || x->db->settings[DB_SETTING_PAGED_BIGINT_KEYS] != BIGINT_KEYS_ON) return 0;
    x->retry_key64 = 1;
    return 1;
}

/* With paged_bigint_keys on, a writer's index has 64-bit keys when the
 * catalog has a table keyed by BIGINT: decided before the tree opens,
 * since its entries' width follows. An index without one stays readable
 * by readers that predate 64-bit keys. */
static int wants_key64(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    db_table_t *t;
    if (db->settings[DB_SETTING_PAGED_BIGINT_KEYS] != BIGINT_KEYS_ON) return 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (!t->temporary && t->primary != DB_NONE &&
            ((db_column_t *)ds_vec_at(&t->columns, t->primary))->type == DB_BIGINT) return 1;
    }
    return 0;
}

/* Namespaces below top are a table's; a 64-bit key group's come from the
 * top down. 0 when they would meet. */
int db_isnap_reserve(db_isnap_t *x, unsigned long top)
{
    if (x->next_sub && top >= x->next_sub) return 0;
    if (top > x->space_top) x->space_top = top;
    return 1;
}

db_status_t db_isnap_subspace(db_isnap_t *x, unsigned long *space)
{
    if (!x->next_sub) x->next_sub = MAX_U32 - 1;
    if (x->next_sub <= x->space_top) return db_fail(x->db, DB_LIMIT, 0, "indexed namespace limit exceeded");
    *space = x->next_sub--;
    return DB_OK;
}

int db_isnap_typed(const db_isnap_t *x)
{
    return x->typed;
}

/* A table with a typed posting column is written: a writer's index with
 * postings takes typed postings (versions 6 and 8) when
 * paged_secondary_types allows it. */
void db_isnap_need_typed(db_isnap_t *x)
{
    if (x->writing && x->secondary && x->db->settings[DB_SETTING_PAGED_SECONDARY_TYPES]) x->typed = 1;
}

int db_isnap_lexemes(const db_isnap_t *x)
{
    return x->lexemes;
}

/* A table with a text index's tsvectors is written: a writer's index with
 * typed postings posts them by lexeme (versions 17 to 32) when
 * paged_text_postings allows it. */
void db_isnap_need_lexemes(db_isnap_t *x)
{
    if (x->writing && x->secondary && x->typed && x->db->settings[DB_SETTING_PAGED_TEXT_POSTINGS]) x->lexemes = 1;
}

int db_isnap_lists(const db_isnap_t *x)
{
    return x && x->lists;
}

static unsigned long get_word(const unsigned char *src)
{
    return (unsigned long)src[0] | ((unsigned long)src[1] << 8) |
           ((unsigned long)src[2] << 16) | ((unsigned long)src[3] << 24);
}

static unsigned long version_of(const db_isnap_t *x)
{
    return INDEX_VERSION + (x->secondary ? POSTING_BIT : 0) + (x->wide ? WIDE_BIT : 0) +
           (x->secondary && x->typed ? TYPED_BIT : 0) + (x->key64 ? KEY64_BIT : 0) +
           (x->secondary && x->typed && x->lexemes ? LEXEME_BIT : 0) + (x->secondary && x->lists ? LIST_BIT : 0);
}

static void read_version(db_isnap_t *x, const unsigned char *header)
{
    unsigned long bits;
    bits = get_word(header + 4) - INDEX_VERSION;
    x->secondary = (bits & POSTING_BIT) != 0;
    x->wide = (bits & WIDE_BIT) != 0;
    x->typed = (bits & TYPED_BIT) != 0;
    x->key64 = (bits & KEY64_BIT) != 0;
    x->lexemes = (bits & LEXEME_BIT) != 0;
    x->lists = (bits & LIST_BIT) != 0;
}

static int supported_version(const unsigned char *header)
{
    unsigned long version;
    version = get_word(header + 4);
    return version >= INDEX_VERSION && version <= LAST_VERSION &&
           (!((version - INDEX_VERSION) & TYPED_BIT) || ((version - INDEX_VERSION) & POSTING_BIT)) &&
           (!((version - INDEX_VERSION) & LEXEME_BIT) || ((version - INDEX_VERSION) & TYPED_BIT)) &&
           (!((version - INDEX_VERSION) & LIST_BIT) || ((version - INDEX_VERSION) & POSTING_BIT));
}

static void set_word(unsigned char *dst, unsigned long value)
{
    int i;
    for (i = 0; i < 4; i++) { dst[i] = (unsigned char)value; value >>= 8; }
}

static size_t value_bytes(const db_isnap_t *x)
{
    return x->key64 ? VALUE64_BYTES : VALUE32_BYTES;
}

/* An entry's words as stored; 0 when one does not fit its width. */
static int put_words(const db_isnap_t *x, unsigned char *value, const unsigned long *words)
{
    size_t i;
    for (i = 0; i < 6; i++) {
        if (x->key64 && i >= 3) {
            set_word(value + 12 + (i - 3) * 8, words[i] & MAX_U32);
            set_word(value + 16 + (i - 3) * 8, (words[i] >> 16) >> 16);
        } else {
            if (words[i] > MAX_U32) return 0;
            set_word(value + i * 4, words[i]);
        }
    }
    return 1;
}

static void get_words(const db_isnap_t *x, const unsigned char *value, unsigned long *words)
{
    size_t i;
    for (i = 0; i < 6; i++)
        words[i] = x->key64 && i >= 3 ? get_word(value + 12 + (i - 3) * 8) |
                                        ((get_word(value + 16 + (i - 3) * 8) << 16) << 16)
                                      : get_word(value + i * 4);
}

static int checked(const unsigned char *page)
{
    return get_word(page + DB_PAGE_BYTES - 4) == db_crc32(0, page, DB_PAGE_BYTES - 4);
}

static void seal(unsigned char *page)
{
    set_word(page + DB_PAGE_BYTES - 4, db_crc32(0, page, DB_PAGE_BYTES - 4));
}

static unsigned long data_count(const void *impl)
{
    return ((const db_isnap_t *)impl)->pages;
}

static unsigned long index_count(const void *impl)
{
    return ((const db_isnap_t *)impl)->index_pages;
}

static ds_status_t data_read(void *impl, unsigned long number, void *out)
{
    db_isnap_t *x;
    x = (db_isnap_t *)impl;
    if (number >= x->pages) { memset(out, 0, DB_PAGE_BYTES); return DS_OK; }
    x->stats.data_reads++;
    return ds_page_store_read(&x->file, 1 + number, out);
}

static ds_status_t data_write(void *impl, unsigned long number, const void *buf)
{
    db_isnap_t *x;
    ds_status_t rc;
    x = (db_isnap_t *)impl;
    if (!x->writing || number >= x->capacity) return DS_ERR_INVALID;
    rc = ds_page_store_write(&x->file, 1 + number, buf);
    if (rc == DS_OK && number >= x->pages) x->pages = number + 1;
    return rc;
}

static ds_status_t index_read(void *impl, unsigned long number, void *out)
{
    db_isnap_t *x;
    unsigned char page[DB_PAGE_BYTES];
    ds_status_t rc;
    x = (db_isnap_t *)impl;
    if (number >= x->index_pages) { memset(out, 0, TREE_BYTES); return DS_OK; }
    x->stats.index_reads++;
    rc = ds_page_store_read(&x->file, 1 + x->capacity + number, page);
    if (rc != DS_OK) return rc;
    if (!checked(page) || memcmp(page, "DSIP", 4) || get_word(page + 4) != number ||
        get_word(page + 8) != x->capacity) return DS_ERR_INVALID;
    memcpy(out, page + 12, TREE_BYTES);
    return DS_OK;
}

static ds_status_t index_write(void *impl, unsigned long number, const void *buf)
{
    db_isnap_t *x;
    unsigned char page[DB_PAGE_BYTES];
    ds_status_t rc;
    x = (db_isnap_t *)impl;
    if (!x->writing) return DS_ERR_INVALID;
    if (number >= MAX_U32 - 1 - x->capacity) return DS_ERR_OVERFLOW;
    memcpy(page, "DSIP", 4);
    set_word(page + 4, number);
    set_word(page + 8, x->capacity);
    memcpy(page + 12, buf, TREE_BYTES);
    seal(page);
    rc = ds_page_store_write(&x->file, 1 + x->capacity + number, page);
    if (rc == DS_OK && number >= x->index_pages) x->index_pages = number + 1;
    return rc;
}

static ds_status_t sync_view(void *impl)
{
    db_isnap_t *x;
    x = (db_isnap_t *)impl;
    return x->writing ? ds_page_store_sync(&x->file) : DS_OK;
}

static ds_status_t no_truncate(void *impl, unsigned long pages)
{
    (void)impl;
    (void)pages;
    return DS_ERR_UNSUPPORTED;
}

static void close_view(void *impl)
{
    db_isnap_t *x;
    x = (db_isnap_t *)impl;
    if (x->ready) ds_pager_discard(&x->pager);
    ds_page_store_close(&x->file);
    db_free(x->db, x);
}

static const ds_page_store_ops_t data_ops = {
    "dsadb snapshot", 0, data_read, data_write, sync_view, data_count, no_truncate, close_view
};
static const ds_page_store_ops_t index_ops = {
    "dsadb index", 0, index_read, index_write, sync_view, index_count, no_truncate, NULL
};

static void init_views(db_isnap_t *x, db_t *db, ds_page_store_t *file)
{
    memset(x, 0, sizeof(*x));
    x->db = db;
    x->file = *file;
    x->data.ops = &data_ops;
    x->data.impl = x;
    x->data.page_size = DB_PAGE_BYTES;
    x->index.ops = &index_ops;
    x->index.impl = x;
    x->index.page_size = TREE_BYTES;
}

db_isnap_t *db_isnap_reader(db_t *db)
{
    if (db && db->read_store && db->live_index) return db->live_index;
    if (!db || !db->read_store || db->read_store->ops != &data_ops) return NULL;
    return (db_isnap_t *)db->read_store->impl;
}

void db_indexed_stats(db_t *db, db_indexed_stats_t *out)
{
    db_isnap_t *x;
    if (!out) return;
    x = db_isnap_reader(db);
    if (!x) memset(out, 0, sizeof(*out));
    else *out = x->stats;
}

/* The upper word is a file-local namespace. A table owns four adjacent
 * namespaces (five in a live tree), followed in v2 by any postings. */
static unsigned long tree_key(unsigned long space, unsigned long key)
{
    return space * 65536UL * 65536UL + key;
}

db_status_t db_isnap_put(db_isnap_t *x, unsigned long space, unsigned long key,
                         const unsigned long *words)
{
    unsigned char value[VALUE64_BYTES];
    ds_status_t rc;
    if (space > MAX_U32 || key > MAX_U32) return db_fail(x->db, DB_LIMIT, 0, "indexed key too large");
    if (!put_words(x, value, words)) return db_fail(x->db, DB_LIMIT, 0, "indexed location too large");
    rc = ds_pbtree_put(&x->tree, tree_key(space, key), value);
    if (rc == DS_EXISTS) return db_fail(x->db, DB_CORRUPT, 0, "duplicate snapshot index key");
    return rc == DS_OK ? DB_OK : db_store_error(x->db, rc);
}

db_status_t db_isnap_get(db_isnap_t *x, unsigned long space, unsigned long key,
                         unsigned long *words)
{
    unsigned char value[VALUE64_BYTES];
    ds_status_t rc;
    rc = ds_pbtree_get(&x->tree, tree_key(space, key), value);
    if (rc == DS_NOT_FOUND) return db_fail(x->db, DB_CORRUPT, 0, "missing snapshot index entry");
    if (rc != DS_OK) return db_store_error(x->db, rc);
    get_words(x, value, words);
    return DB_OK;
}

/* Random bulk probes have little locality in the four-frame open-time
 * cache. Give one call a bounded, independent read-only pager over the
 * same immutable index. No persistent memory charge or shared cursor
 * mutation. A failed optional allocation leaves the normal path usable. */
struct db_bulk_index {
    ds_pager_t pager;
    ds_pbtree_t tree;
};

db_bulk_index_t *db_isnap_bulk_open(db_isnap_t *x, size_t count)
{
    size_t frames;
    db_bulk_index_t *bulk;
    db_status_t saved;
    if (count < 64 || x->writing || x->index_pages <= 4) return NULL;
    frames = db_memory_room(x->db) / (16 * DB_PAGE_BYTES);
    if (frames > count / 4) frames = count / 4;
    if (frames > x->index_pages) frames = x->index_pages;
    if (frames > 128) frames = 128;
    if (frames <= 4) return NULL;
    saved = x->db->allocation_error;
    bulk = (db_bulk_index_t *)db_alloc(x->db, sizeof(*bulk));
    if (bulk && ds_pager_init(&bulk->pager, &x->index, frames, NULL, &x->db->context) == DS_OK) {
        bulk->tree = x->tree;
        bulk->tree.pager = &bulk->pager;
        return bulk;
    }
    db_free(x->db, bulk);
    x->db->allocation_error = saved;
    return NULL;
}

void db_isnap_bulk_close(db_t *db, db_bulk_index_t *bulk)
{
    if (!bulk) return;
    ds_pager_discard(&bulk->pager);
    db_free(db, bulk);
}

/* ---- posting lists ------------------------------------------------------- */

/* A list's bytes, on from where the last one ended: its page and offset
 * in *page and *offset. The page being filled stays pinned until
 * db_isnap_list_close. */
db_status_t db_isnap_list_write(db_isnap_t *x, const unsigned char *bytes, size_t size,
                                unsigned long *page, unsigned long *offset)
{
    unsigned long next;
    void *data;
    size_t n;
    ds_status_t rc;
    if (!x->writing || !x->lists) return db_fail(x->db, DB_ERROR, 0, "posting lists are not being written");
    if (!x->list_data && x->list_started) {
        rc = ds_pager_get(&x->pager, x->list_page, &data);
        if (rc != DS_OK) return db_store_error(x->db, rc);
        x->list_data = (unsigned char *)data;
    }
    if (!x->list_data || x->list_used == LIST_BYTES) {
        rc = ds_pager_new(&x->pager, &next, &data);
        if (rc != DS_OK) return db_store_error(x->db, rc);
        if (x->list_data) {
            set_word(x->list_data, next + 1);
            rc = ds_pager_mark_dirty(&x->pager, x->list_page);
            if (rc == DS_OK) rc = ds_pager_unpin(&x->pager, x->list_page);
            if (rc != DS_OK) return db_store_error(x->db, rc);
        }
        x->list_page = next;
        x->list_data = (unsigned char *)data;
        x->list_used = 0;
        x->list_started = 1;
    }
    *page = x->list_page;
    *offset = (unsigned long)x->list_used;
    while (size) {
        if (x->list_used == LIST_BYTES) {
            rc = ds_pager_new(&x->pager, &next, &data);
            if (rc != DS_OK) return db_store_error(x->db, rc);
            set_word(x->list_data, next + 1);
            rc = ds_pager_mark_dirty(&x->pager, x->list_page);
            if (rc == DS_OK) rc = ds_pager_unpin(&x->pager, x->list_page);
            if (rc != DS_OK) return db_store_error(x->db, rc);
            x->list_page = next;
            x->list_data = (unsigned char *)data;
            x->list_used = 0;
        }
        n = LIST_BYTES - x->list_used;
        if (n > size) n = size;
        memcpy(x->list_data + 4 + x->list_used, bytes, n);
        x->list_used += n;
        bytes += n;
        size -= n;
    }
    return DB_OK;
}

/* The page being filled goes back to the pager (dirty); the next list
 * goes on in it. */
db_status_t db_isnap_list_close(db_isnap_t *x)
{
    ds_status_t rc;
    if (!x->list_data) return DB_OK;
    rc = ds_pager_mark_dirty(&x->pager, x->list_page);
    if (rc == DS_OK) rc = ds_pager_unpin(&x->pager, x->list_page);
    x->list_data = NULL;
    return rc == DS_OK ? DB_OK : db_store_error(x->db, rc);
}

/* A list's bytes from (page, offset), through the walk's pager when it has
 * one: size bytes into out, page and offset moved past them. */
db_status_t db_isnap_list_read(db_isnap_t *x, db_index_walk_t *walk, unsigned long *page,
                               unsigned long *offset, unsigned char *out, size_t size)
{
    ds_pager_t *pager;
    void *data;
    size_t n;
    unsigned long next;
    ds_status_t rc;
    pager = walk && walk->bulk ? &walk->bulk->pager : &x->pager;
    while (size) {
        if (*offset > LIST_BYTES || *page == 0 || (!x->writing && *page >= x->index_pages))
            return db_fail(x->db, DB_CORRUPT, 0, "invalid snapshot posting list");
        rc = ds_pager_get(pager, *page, &data);
        if (rc != DS_OK) return db_store_error(x->db, rc);
        n = LIST_BYTES - *offset;
        if (n > size) n = size;
        memcpy(out, (unsigned char *)data + 4 + *offset, n);
        next = get_word((unsigned char *)data);
        rc = ds_pager_unpin(pager, *page);
        if (rc != DS_OK) return db_store_error(x->db, rc);
        out += n;
        size -= n;
        *offset += (unsigned long)n;
        if (*offset == LIST_BYTES && size) {
            if (!next) return db_fail(x->db, DB_CORRUPT, 0, "invalid snapshot posting list");
            *page = next - 1;
            *offset = 0;
        }
    }
    return DB_OK;
}

/* Each ordered scan stays in a single tree namespace. Reverse live
 * directories use complemented keys, so both directions advance in
 * leaf order. An overlay can win the merge several times before the
 * base iterator moves. DSA copies its current value across pager misses. */
static db_status_t walk_lower(db_isnap_t *x, unsigned long space, unsigned long key,
                               unsigned long *last, unsigned long *words, db_index_walk_t *walk)
{
    ds_pbtree_iter_t *it;
    ds_status_t rc;
    unsigned long target;
    it = &walk->iter;
    target = tree_key(space, key);
    if (!it->tree) {
        rc = ds_pbtree_iter_init(it, walk->bulk ? &walk->bulk->tree : &x->tree, target);
        if (rc != DS_OK) {
            /* Failed iterator initialization owns no allocation. */
            memset(it, 0, sizeof(*it));
            return db_store_error(x->db, rc);
        }
        if (ds_pbtree_iter_valid(it) && it->key < target)
            return db_fail(x->db, DB_CORRUPT, 0, "invalid index traversal");
    } else {
        while (ds_pbtree_iter_valid(it) && it->key < target) {
            if (DB_INTERRUPTED(x->db)) return DB_CANCELLED;
            rc = ds_pbtree_iter_next(it);
            if (rc != DS_OK) return db_store_error(x->db, rc);
        }
    }
    if (!ds_pbtree_iter_valid(it) || it->key > tree_key(space, MAX_U32)) return DB_DONE;
    *last = it->key & MAX_U32;
    get_words(x, it->value, words);
    return DB_OK;
}

db_status_t db_isnap_advance(db_isnap_t *x, unsigned long space, unsigned long key,
                             unsigned long *last, unsigned long *words, db_index_walk_t *walk)
{
    db_index_walk_t temp;
    db_status_t status;
    if (walk && !walk->bulk) return walk_lower(x, space, key, last, words, walk);
    /* Unordered probes share the cache but seek independently. */
    memset(&temp, 0, sizeof(temp));
    if (walk) temp.bulk = walk->bulk;
    status = walk_lower(x, space, key, last, words, &temp);
    ds_pbtree_iter_destroy(&temp.iter);
    return status;
}

/* The first entry at or after (space, key), before end_space's: its
 * namespace, key and words in found_space, found_key and words; DB_DONE
 * past them. The walk's iterator steps on, as walk_lower's does. */
db_status_t db_isnap_entry(db_isnap_t *x, db_index_walk_t *walk, unsigned long space, unsigned long key,
                           unsigned long end_space, unsigned long *found_space, unsigned long *found_key,
                           unsigned long *words)
{
    ds_pbtree_iter_t *it;
    ds_status_t rc;
    unsigned long target;
    it = &walk->iter;
    target = tree_key(space, key);
    if (!it->tree) {
        rc = ds_pbtree_iter_init(it, walk->bulk ? &walk->bulk->tree : &x->tree, target);
        if (rc != DS_OK) {
            memset(it, 0, sizeof(*it));
            return db_store_error(x->db, rc);
        }
    } else {
        while (ds_pbtree_iter_valid(it) && it->key < target) {
            if (DB_INTERRUPTED(x->db)) return DB_CANCELLED;
            rc = ds_pbtree_iter_next(it);
            if (rc != DS_OK) return db_store_error(x->db, rc);
        }
    }
    if (!ds_pbtree_iter_valid(it) || it->key < target || it->key >= tree_key(end_space, 0)) return DB_DONE;
    *found_space = (it->key >> 16) >> 16;
    *found_key = it->key & MAX_U32;
    get_words(x, it->value, words);
    return DB_OK;
}

void db_isnap_probe(db_isnap_t *x, int primary)
{
    if (primary) x->stats.key_probes++;
    else x->stats.id_probes++;
}

db_status_t db_isnap_verify(db_t *db)
{
    db_isnap_t *x;
    ds_status_t rc;
    x = db_isnap_reader(db);
    if (!x) return DB_OK;
    rc = ds_pbtree_verify(&x->tree, &db->context);
    return rc == DS_OK ? DB_OK : db_store_error(db, rc);
}

/* The tree's cached pages: 20 while it is written; a paged writer's, whose
 * every update looks up its slot's row id here, a 64th of its memory
 * budget (4 to 4096); a reader's, whose random probes would read and
 * check a page of it each when it does not hold them, a 128th, no more
 * than the tree's pages (4 to 4096). */
static size_t index_frames(const db_isnap_t *x)
{
    size_t frames;
    if (x->writing) return 20;
    if (!db_live_paged_writer(x->db)) {
        frames = x->db->config.memory_limit / 128 / DB_PAGE_BYTES;
        if (frames > x->index_pages) frames = x->index_pages;
        return frames < 4 ? 4 : frames > 4096 ? 4096 : frames;
    }
    frames = x->db->config.memory_limit / 64 / DB_PAGE_BYTES;
    return frames < 4 ? 4 : frames > 4096 ? 4096 : frames;
}

static db_status_t open_tree(db_isnap_t *x)
{
    ds_status_t rc;
    if (sizeof(unsigned long) < 8)
        return db_fail(x->db, DB_FORMAT, 0, "indexed snapshots require 64-bit unsigned long");
    rc = ds_pager_init(&x->pager, &x->index, index_frames(x), NULL, &x->db->context);
    if (rc != DS_OK) return db_store_error(x->db, rc);
    x->ready = 1;
    rc = ds_pbtree_open(&x->tree, &x->pager, value_bytes(x));
    return rc == DS_OK ? DB_OK : db_store_error(x->db, rc);
}

/* On success the view owns the original store. A resident import reads
 * only the authoritative data region, allowing an index to be rebuilt. */
db_status_t db_isnap_wrap(db_t *db, ds_page_store_t *store, int paged)
{
    unsigned char header[DB_PAGE_BYTES];
    db_isnap_t *x;
    db_status_t status;
    ds_status_t rc;
    unsigned long n, data, index;
    n = ds_page_store_count(store);
    rc = ds_page_store_read(store, 0, header);
    if (rc != DS_OK) return db_store_error(db, rc);
    if (memcmp(header, "DSIX", 4)) return DB_OK;
    if (!checked(header)) return db_fail(db, DB_CORRUPT, 0, "bad indexed snapshot header");
    if (!supported_version(header) || get_word(header + 8) != DB_PAGE_BYTES)
        return db_fail(db, DB_FORMAT, 0, "unsupported indexed snapshot version");
    data = get_word(header + 12);
    index = get_word(header + 16);
    if (!data || index < 2 || data >= n || n - 1 - data != index)
        return db_fail(db, DB_CORRUPT, 0, "invalid snapshot region sizes");
    x = (db_isnap_t *)db_alloc(db, sizeof(*x));
    if (!x) return db_alloc_error(db);
    init_views(x, db, store);
    read_version(x, header);
    x->pages = x->capacity = data;
    x->index_pages = index;
    status = paged ? open_tree(x) : DB_OK;
    if (status == DB_OK && paged && (x->tree.root != get_word(header + 20) ||
        x->tree.height != get_word(header + 24) || x->tree.count != get_word(header + 28) ||
        x->tree.free_head != 0))
        status = db_fail(db, DB_CORRUPT, 0, "snapshot index metadata mismatch");
    if (status != DB_OK) {
        if (x->ready) ds_pager_discard(&x->pager);
        db_free(db, x);
        return status;
    }
    x->stats.data_pages = data;
    x->stats.index_pages = index;
    x->stats.entries = x->tree.count;
    x->stats.height = x->tree.height;
    *store = x->data;
    return DB_OK;
}

db_status_t db_isnap_encode(db_t *db, ds_page_store_t *file)
{
    db_isnap_t x;
    db_status_t status;
    ds_status_t rc;
    unsigned char header[DB_PAGE_BYTES];
    init_views(&x, db, file);
    x.writing = 1;
    x.secondary = db->settings[DB_SETTING_PAGED_SECONDARY] != 0;
    x.lists = db->settings[DB_SETTING_PAGED_SECONDARY] == DB_PAGED_SECONDARY_LISTS;
    x.key64 = wants_key64(db);
    status = db_snapshot_layout(db, NULL, NULL, &x.capacity);
    if (status != DB_OK) return status;
    if (!x.capacity || x.capacity > MAX_U32 - 3)
        return db_fail(db, DB_LIMIT, 0, "indexed snapshot too large");
    status = open_tree(&x);
    if (status == DB_OK) status = db_snapshot_layout(db, &x.data, &x, NULL);
    if (status == DB_OK && (x.pages != x.capacity || x.tree.count > MAX_U32))
        status = db_fail(db, DB_LIMIT, 0, "snapshot layout or entry count exceeds format");
    if (status == DB_OK) {
        rc = ds_pbtree_sync(&x.tree);
        if (rc == DS_OK) rc = ds_pager_flush(&x.pager);
        if (rc == DS_OK) rc = ds_pbtree_verify(&x.tree, &db->context);
        if (rc != DS_OK) status = db_store_error(db, rc);
    }
    if (x.ready) ds_pager_discard(&x.pager);
    if (status != DB_OK) return status;
    memset(header, 0, sizeof(header));
    memcpy(header, "DSIX", 4);
    set_word(header + 4, version_of(&x));
    set_word(header + 8, DB_PAGE_BYTES);
    set_word(header + 12, x.pages);
    set_word(header + 16, x.index_pages);
    set_word(header + 20, x.tree.root);
    set_word(header + 24, x.tree.height);
    set_word(header + 28, x.tree.count);
    seal(header);
    rc = ds_page_store_write(file, 0, header);
    if (rc == DS_OK) rc = ds_page_store_sync(file);
    return rc == DS_OK ? DB_OK : db_store_error(db, rc);
}

/* A live index has no private copy of the data. Its bookmarks name bytes
 * in the compacted DSDL segment at the start of the WAL-backed store.
 * A later commit can grow that segment's last page, never its prefix. */
int db_live_index_stats(db_t *db, db_live_index_stats_t *out)
{
    int active;
    active = db && db->read_store && db->live_index;
    if (out) {
        if (active) *out = db->live_index->live;
        else memset(out, 0, sizeof(*out));
    }
    return active;
}

void db_live_index_read(db_t *db)
{
    db->live_index->stats.data_reads++;
}

void db_live_index_restore(db_t *db, const db_live_index_stats_t *stats)
{
    db->live_index->live = *stats;
}

void db_live_index_segment(db_t *db)
{
    db->live_index->live.tail_segments++;
}

void db_live_index_change(db_t *db, int kind, int first_slot, int first_block)
{
    db_live_index_stats_t *stats;
    stats = &db->live_index->live;
    if (kind == ST_INSERT) stats->inserts++;
    else if (kind == ST_UPDATE) stats->updates++;
    else stats->deletes++;
    if (first_slot) stats->changed_slots++;
    if (first_block) stats->changed_blocks++;
}

db_status_t db_live_index_base(db_t *db, unsigned long serial, unsigned long entries,
                               unsigned long pages, size_t used)
{
    db_isnap_t *x;
    x = db->live_index;
    if (x->live.base_serial != serial || x->stats.entries != entries ||
        x->live.base_pages != pages || x->last_used != used)
        return db_fail(db, DB_CORRUPT, 0, "live index does not match compacted segment");
    return DB_OK;
}

void db_live_index_close(db_t *db)
{
    if (db->live_index) {
        close_view(db->live_index);
        db->live_index = NULL;
    }
}

/* The index's pages: sealed as the store's are when it is encrypted. */
static db_status_t live_file(db_t *db, int fd, int writing, db_isnap_t **out)
{
    ds_page_store_t file, inner;
    db_isnap_t *x;
    ds_status_t rc;
    rc = ds_page_store_posix_fd(db_store_keys(db) ? &inner : &file, fd,
                                db_store_keys(db) ? DB_CIPHER_PAGE : DB_PAGE_BYTES, &db->context);
    if (rc != DS_OK) {
        (void)close(fd);
        return db_store_error(db, rc);
    }
    if (db_store_keys(db) && db_cipher_store(db, &file, &inner, db_store_keys(db), DB_MEMBER_INDEX) != DB_OK) {
        ds_page_store_close(&inner);
        return db->error.code;
    }
    x = (db_isnap_t *)db_alloc(db, sizeof(*x));
    if (!x) { ds_page_store_close(&file); return db_alloc_error(db); }
    init_views(x, db, &file);
    x->writing = writing;
    x->secondary = writing && db->settings[DB_SETTING_PAGED_SECONDARY];
    x->lists = writing && db->settings[DB_SETTING_PAGED_SECONDARY] == DB_PAGED_SECONDARY_LISTS;
    x->key64 = writing && (db->rebuild_key64 || wants_key64(db));
    *out = x;
    return DB_OK;
}

/* The index is optional. Reject a stale instance, a short copy or a
 * damaged manifest before reading any schema through it. Once adopted,
 * an error reading an individual tree page is an ordinary query error. */
/* The index in fd as a view, for its pages in data (their instance):
 * NULL when it is not theirs, or not one at all. fd is taken. */
static db_isnap_t *index_view(db_t *db, int fd, ds_page_store_t *data, const char *instance)
{
    unsigned char header[DB_PAGE_BYTES];
    struct stat info;
    db_isnap_t *x;
    db_error_t saved;
    db_status_t allocation;
    unsigned long pages, count;
    size_t page;
    page = db_store_keys(db) ? DB_CIPHER_PAGE : DB_PAGE_BYTES;
    /* No link (0) is a generation an online compaction has just replaced:
     * opened with its pages, it is still theirs. */
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_nlink > 1 ||
        info.st_size < 3 * (off_t)page || info.st_size % (off_t)page) {
        (void)close(fd);
        return NULL;
    }
    x = NULL;
    saved = db->error;
    allocation = db->allocation_error;
    if (live_file(db, fd, 0, &x) != DB_OK) goto ignore;
    if (ds_page_store_read(&x->file, 0, header) != DS_OK || memcmp(header, "DSLI", 4) ||
        !checked(header) || !supported_version(header) ||
        get_word(header + 8) != DB_PAGE_BYTES || !*instance || memcmp(header + 44, instance, 16)) goto ignore;
    read_version(x, header);
    pages = get_word(header + 12);
    count = ds_page_store_count(data);
    x->index_pages = get_word(header + 16);
    x->last_used = get_word(header + 32);
    if (!pages || pages > count || !x->last_used || x->last_used > DB_PAGE_BYTES - 20 ||
        x->index_pages < 2 || x->index_pages + 1 != ds_page_store_count(&x->file)) goto ignore;
    if (open_tree(x) != DB_OK || x->tree.root != get_word(header + 20) ||
        x->tree.height != get_word(header + 24) || x->tree.count != get_word(header + 28) ||
        x->tree.free_head) goto ignore;
    x->stats.data_pages = count;
    x->stats.index_pages = x->index_pages;
    x->stats.entries = x->tree.count;
    x->stats.height = x->tree.height;
    x->live.base_pages = pages;
    x->live.base_serial = (get_word(header + 40) * 65536UL * 65536UL) + get_word(header + 36);
    return x;
ignore:
    if (x) close_view(x);
    db->error = saved;
    db->allocation_error = allocation;
    return NULL;
}

void db_live_index_open(db_t *db)
{
    int fd;
    if (sizeof(unsigned long) < 8) return;
    /* The generation's own, opened with its pages (live.c). */
    fd = db_live_index_descriptor(db);
    if (fd < 0) return;
    if (!*db_store_instance(db)) {
        (void)close(fd);
        return;
    }
    db->live_index = index_view(db, fd, db->read_store, db->instance);
}

db_status_t db_live_index_view(db_t *db, unsigned long generation, ds_page_store_t *data, const char *instance,
                               db_isnap_t **out)
{
    int fd;
    *out = NULL;
    if (sizeof(unsigned long) < 8) return DB_DONE;
    fd = db_live_generation_index(db, generation);
    if (fd < 0) return DB_DONE;
    *out = index_view(db, fd, data, instance);
    return *out ? DB_OK : DB_DONE;
}

void db_live_index_view_close(db_isnap_t *x)
{
    if (x) close_view(x);
}

/* The index's header, for the store's pages (from: another generation's,
 * NULL: its own) and their instance (NULL: the store's). */
static db_status_t finish_tree_at(db_t *db, db_isnap_t *x, ds_page_store_t *from, const char *instance,
                                  unsigned long serial, unsigned long pages, unsigned long used)
{
    unsigned char header[DB_PAGE_BYTES], last[DB_PAGE_BYTES];
    ds_status_t rc;
    db_status_t status;
    if (!pages || pages > MAX_U32 || x->tree.count > MAX_U32)
        return db_fail(db, DB_LIMIT, 0, "live index exceeds format limits");
    if (from) {
        rc = ds_page_store_read(from, pages - 1, last);
        status = rc == DS_OK ? DB_OK : db_store_error(db, rc);
    } else status = db_store_read(db, pages - 1, last);
    if (status != DB_OK) return status;
    if (!checked(last) || memcmp(last, "DSDL", 4) || get_word(last + 8) != pages - 1)
        return db_fail(db, DB_CORRUPT, 0, "invalid compacted store tail");
    rc = ds_pbtree_sync(&x->tree);
    if (rc == DS_OK) rc = ds_pager_flush(&x->pager);
    if (rc == DS_OK) rc = ds_pbtree_verify(&x->tree, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    memset(header, 0, sizeof(header));
    memcpy(header, "DSLI", 4);
    set_word(header + 4, version_of(x));
    set_word(header + 8, DB_PAGE_BYTES);
    set_word(header + 12, pages);
    set_word(header + 16, x->index_pages);
    set_word(header + 20, x->tree.root);
    set_word(header + 24, x->tree.height);
    set_word(header + 28, x->tree.count);
    if (used > get_word(last + 12))
        return db_fail(db, DB_CORRUPT, 0, "short compacted store tail");
    set_word(header + 32, used ? used : get_word(last + 12));
    set_word(header + 36, serial);
    set_word(header + 40, (serial >> 16) >> 16);
    memcpy(header + 44, instance ? instance : db->instance, 16);
    seal(header);
    rc = ds_page_store_write(&x->file, 0, header);
    if (rc == DS_OK) rc = ds_page_store_sync(&x->file);
    return rc == DS_OK ? DB_OK : db_store_error(db, rc);
}

static db_status_t finish_live_tree(db_t *db, db_isnap_t *x, unsigned long serial,
                                    unsigned long pages, unsigned long used)
{
    return finish_tree_at(db, x, NULL, NULL, serial, pages, used);
}

/* Avoid replacing an unrelated file in a pre-existing store directory
 * (an encrypted store's index is read through its seal). */
static int replaceable_index(db_t *db, int dir)
{
    struct stat st;
    unsigned char magic[DB_PAGE_BYTES];
    char name[DB_LIVE_NAME_BYTES];
    int fd, ok;
    db_live_name(db, DB_LIVE_INDEX_NAME, name);
    fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT;
    ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
         (db_store_keys(db) ? db_cipher_first_page(db_store_keys(db), fd, DB_MEMBER_INDEX, magic)
                            : read(fd, magic, 4) == 4) && !memcmp(magic, "DSLI", 4);
    (void)close(fd);
    return ok;
}

db_status_t db_live_index_publish(db_t *db, ds_page_store_t *existing, int streaming)
{
    int dir, fd, attempt, rc;
    unsigned long pages, serial, used;
    db_status_t status;
    db_isnap_t *x;
    char temp[80], name[DB_LIVE_NAME_BYTES];
    if (!db) return DB_ERROR;
    /* VACUUM (INDEXED) on a paged writer: online. */
    if (!existing && !streaming && db->writer && db_live_paged_writer(db)) return db_live_compact_online(db);
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    dir = db_live_directory(db);
    if (streaming && (!db->writer || existing))
        return db_fail(db, DB_STATE, 0, "streaming compaction requires an indexed writer");
    if (dir < 0 || (db->read_store && !streaming) || db->transaction || db->standby)
        return db_fail(db, DB_STATE, 0, "indexed vacuum requires an idle writable live database");
    if (db->readers || db->parked || db_prepared_count(db) || (db->live_index && !streaming))
        return db_fail(db, DB_BUSY, 0, "finish readers and transactions before indexed vacuum");
    if (sizeof(unsigned long) < 8)
        return db_fail(db, DB_LIMIT, 0, "live indexes require 64-bit unsigned long");
    if (!replaceable_index(db, dir))
        return db_fail(db, DB_IO, 0, "refusing to overwrite an unrecognized dsadb.idx");
    pages = serial = used = 0;
    if (!existing && !*db_store_instance(db))
        return db_fail(db, DB_IO, 0, "cannot establish physical store identity");
    /* The directory lock serializes publishers. A defunct writer's file
     * is never adopted, overwritten or mistaken for a published tree. */
    for (attempt = 0; attempt < 100; attempt++) {
        sprintf(temp, ".dsadb-index-%ld-%d", (long)getpid(), attempt);
        fd = openat(dir, temp, O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return db_fail(db, DB_IO, 0, "cannot create live index");
    x = NULL;
    status = live_file(db, fd, 1, &x);
    if (status == DB_OK) status = open_tree(x);
    if (status == DB_OK && existing) {
        status = db_scan_compacted(db, existing, x, &serial, &pages, &used);
        /* A rebuild meets the catalog as it scans: past a table keyed by
         * BIGINT, db_rebuild_live_index starts over with 64-bit keys. */
        if (status != DB_OK && x->retry_key64) db->rebuild_key64 = 1;
        if (status == DB_OK && !*db_store_instance(db))
            status = db_fail(db, DB_IO, 0, "cannot establish physical store identity");
    } else if (status == DB_OK) {
        if (streaming) status = db_write_paged_base(db, x);
        else {
            db->live_index = x;
            status = db_vacuum(db);
            db->live_index = NULL;
        }
        if (status == DB_OK) {
            pages = db_store_pages(db);
            serial = db_stream_serial(db);
        }
    }
    if (status == DB_OK) status = finish_live_tree(db, x, serial, pages, used);
    if (x) close_view(x);
    db_live_name(db, DB_LIVE_INDEX_NAME, name);
    if (status == DB_OK && renameat(dir, temp, dir, name))
        status = db_fail(db, DB_IO, 0, existing ? "live index publication failed" :
                         "vacuum committed but live index publication failed");
    if (status != DB_OK) { (void)unlinkat(dir, temp, 0); return status; }
    do { rc = fsync(dir); } while (rc && errno == EINTR);
    if (rc) return db_fail(db, DB_IO_UNCERTAIN, 0, "live index directory sync failed");
    return DB_OK;
}

db_status_t db_vacuum_indexed(db_t *db)
{
    return db_live_index_publish(db, NULL, 0);
}

/* An online compaction (VACUUM on a paged writer): the writer's committed
 * state written as the base of the store's next generation of files, its
 * pages (live.c) and its index, then published by one rename; readers
 * that have the old files keep reading them. The writer goes on with the
 * new ones, its tables rebased onto the new index (snapshot.c). */
/* A background compaction's child (background.c): a paged writer's image
 * of its tables as the fork left them, and its index, in the next
 * generation's files, each table's live slots noted in maps. The image's
 * serial is its last segment's: the commits since follow it. */
db_status_t db_live_background_paged_image(db_t *db, db_live_next_t *next, char instance[17], db_slot_map_t *maps,
                                           size_t count)
{
    db_isnap_t *x;
    char name[DB_LIVE_NAME_BYTES];
    unsigned long pages;
    db_status_t status;
    int dir, fd;
    x = NULL;
    dir = db_live_directory(db);
    status = db_live_next_create(db, next);
    if (status != DB_OK) return status;
    db_live_generation_name(DB_INSTANCE_NAME, next->generation, name);
    if (!db_store_instance_new(dir, name, instance))
        return db_fail(db, DB_IO, 0, "cannot write the next generation's instance");
    db_live_generation_name(DB_LIVE_INDEX_NAME, next->generation, name);
    do { fd = openat(dir, name, O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600); }
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return db_fail(db, DB_IO, 0, "cannot create the next generation's index");
    status = live_file(db, fd, 1, &x);
    if (status == DB_OK) {
        x->secondary |= db->live_index->secondary;
        x->key64 |= db->live_index->key64;
        status = open_tree(x);
    }
    if (status == DB_OK) status = db_delta_compact_background(db, &next->data, x, maps, count);
    if (status == DB_OK) {
        pages = ds_page_store_count(&next->data);
        status = finish_tree_at(db, x, &next->data, instance, db->stream_serial, pages, 0);
    }
    if (x) close_view(x);
    if (status == DB_OK && ds_page_store_sync(&next->data) != DS_OK)
        status = db_fail(db, DB_IO, 0, "cannot sync the next generation's pages");
    return status;
}

/* The switch of a paged writer's background compaction: the generation
 * published, then the tables its shadow replayed the copied commits onto
 * handed over with its index; without one (or one that cannot be), its
 * index opened, the tables rebased on its image and the commits copied
 * after it replayed now. Past the publication a failure leaves the handle
 * to be reopened. */
db_status_t db_live_background_paged_switch(db_t *db, db_live_next_t *next, const char *instance,
                                            db_paged_shadow_t *shadow)
{
    db_isnap_t *old;
    db_status_t status;
    int checking;
    status = db_live_next_publish(db, next, instance);
    if (status != DB_OK) return status;
    db_paged_runs_close(db);
    if (db->paged) db->paged->runs_blocked = 0;
    old = db->live_index;
    checking = shadow && db_paged_shadow_checking();
    status = shadow && !checking ? db_paged_shadow_install(shadow) : DB_DONE;
    /* Opened before the copy appended its pages. */
    if (status == DB_OK) db->live_index->stats.data_pages = ds_page_store_count(db->read_store);
    if (status == DB_DONE) {
        status = DB_OK;
        db->live_index = NULL;
        db_live_index_open(db);
        if (!db->live_index) status = db_fail(db, DB_CORRUPT, 0, "the new generation's index did not open");
        if (status == DB_OK) status = db_paged_rebase_replay(db);
        if (status == DB_OK && checking) db_paged_shadow_compare(shadow);
    }
    if (status != DB_OK && !db->live_index) db->live_index = old;
    else close_view(old);
    /* Closed: the old generation's files go now, by a thread of their own. */
    if (status == DB_OK && next->remove_later == 2) db_live_retire(db, next->retired);
    if (status != DB_OK) {
        db->uncertain = 1;
        return db_fail(db, DB_IO_UNCERTAIN, 0, "a background compaction published its generation but the writer "
                       "could not take it: reopen the database");
    }
    db->ddl_serial++;
    return DB_OK;
}

db_status_t db_live_compact_online(db_t *db)
{
    db_live_next_t next;
    db_isnap_t *x, *old;
    char name[DB_LIVE_NAME_BYTES], instance[17];
    unsigned long serial, pages;
    db_status_t status;
    int dir, fd;
    double began;
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (!db->writer || !db->live_index || !db_live_paged_writer(db))
        return db_fail(db, DB_STATE, 0, "an online compaction needs a paged writer with a live index");
    if (db->transaction || db->readers || db->parked || db_prepared_count(db))
        return db_fail(db, DB_BUSY, 0, "finish transactions and cursors before an online compaction");
    if (sizeof(unsigned long) < 8) return db_fail(db, DB_LIMIT, 0, "live indexes require 64-bit unsigned long");
    /* A flush in the background first: the new base folds the runs. */
    db_paged_flush_finish(db);
    began = db_wall_seconds();
    dir = db_live_directory(db);
    status = db_live_next_begin(db, &next);
    if (status != DB_OK) return status;
    x = NULL;
    db_live_generation_name(DB_INSTANCE_NAME, next.generation, name);
    if (!db_store_instance_new(dir, name, instance))
        status = db_fail(db, DB_IO, 0, "cannot write the next generation's instance");
    if (status == DB_OK) {
        db_live_generation_name(DB_LIVE_INDEX_NAME, next.generation, name);
        do { fd = openat(dir, name, O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600); }
        while (fd < 0 && errno == EINTR);
        if (fd < 0) status = db_fail(db, DB_IO, 0, "cannot create the next generation's index");
        else status = live_file(db, fd, 1, &x);
    }
    if (status == DB_OK) {
        /* Postings and 64-bit keys stay as the base has them. */
        x->secondary |= db->live_index->secondary;
        x->key64 |= db->live_index->key64;
        status = open_tree(x);
    }
    serial = db->stream_serial + 1;
    if (status == DB_OK) status = db_delta_compact_staged(db, &next.data, x);
    if (status == DB_OK) {
        pages = ds_page_store_count(&next.data);
        status = finish_tree_at(db, x, &next.data, instance, serial, pages, 0);
    }
    if (x) close_view(x);
    if (status == DB_OK) db_live_crash_point(db, 1);
    if (status == DB_OK) status = db_live_next_publish(db, &next, instance);
    if (status != DB_OK) {
        if (!db->uncertain) db_live_next_discard(db, &next);
        return status;
    }
    /* Published: the stream counts the image (a marker for archives, as
     * any compaction), then the tables take the new base. */
    status = db_stream_written(db, 'P');
    old = db->live_index;
    db->live_index = NULL;
    if (status == DB_OK) {
        db_live_index_open(db);
        if (!db->live_index) status = db_fail(db, DB_CORRUPT, 0, "the new generation's index did not open");
    }
    if (status == DB_OK) status = db_paged_rebase(db);
    /* The old generation's runs went with its files; the tails let theirs
     * go. The new base stands for every segment before it. */
    db_paged_runs_close(db);
    if (db->paged) db->paged->runs_blocked = 0;
    if (status != DB_OK && !db->live_index) db->live_index = old;
    else close_view(old);
    if (status != DB_OK) {
        db->uncertain = 1;
        return db_fail(db, DB_IO_UNCERTAIN, 0, "an online compaction published its generation but the writer "
                       "could not take it: reopen the database");
    }
    db_stream_synced(db);
    db->logged_changes = 0;
    db->compact_check = 65536UL;
    db->ddl_serial++;
    db_stat_vacuumed(db, db->compacting);
    if (db_paged_state_of(db)) {
        db->paged->online_compactions++;
        db->paged->online_compaction_last_ms = (db_wall_seconds() - began) * 1000.0;
        db->paged->online_compaction_ms += db->paged->online_compaction_last_ms;
    }
    return DB_OK;
}
