/* Durable runs of paged tables' change tails (runs.h).
 *
 * A run file is pages of 4096 bytes (sealed as the store's when it is
 * encrypted), each ending with the CRC-32 of the rest. Page 0 is the head;
 * then each table's sections, each starting a page: versions of 32 bytes
 * (slot, key, page, offset, ID, edited), owners of 16 (key, slot) and
 * each code set's words of 8, as many as fit a page; its bitmap of slots,
 * its Bloom filter of keys and its state, as bytes; and last the
 * directory: for every table its counts, where each section starts and
 * the first key of each of its pages. Opening reads the head and the
 * directory and keeps the bitmaps and filters in memory; an entry is a
 * binary search of the first keys, then of one page. */
#define _POSIX_C_SOURCE 200809L
#include "runs.h"
#include "snapshot.h"
#include "cipher.h"

#include <dsa/structures/pager.h>
#include <dsa/structures/posix_store.h>

#include <string.h>
#include <unistd.h>

#define RUN_PAGE DB_PAGE_BYTES
#define RUN_ROOM (RUN_PAGE - 4)
#define RUN_VERSION 1UL
#define VERSION_BYTES 32
#define OWNER_BYTES 16
#define CODE_BYTES 8
#define RUN_FRAMES 8
#define BLOOM_BITS_PER_KEY 16UL
#define BLOOM_PROBES 7
#define BLOOM_MAX_BITS (1UL << 30)
#define HEAD_STATS 72
#define HEAD_INSTANCE (HEAD_STATS + 8 * 8)

typedef struct run_section {
    unsigned long first_page, pages, count;
    unsigned long *first_keys;      /* of each page */
} run_section_t;

typedef struct run_table {
    char name[64];
    size_t code_sets;
    int coded;
    unsigned long edited;
    run_section_t versions, owners;
    run_section_t *codes;
    unsigned long bitmap_page, bitmap_bytes, slot_base;
    unsigned char *bitmap;          /* bit per slot from slot_base */
    unsigned long bloom_page, bloom_bytes, bloom_keys;
    unsigned char *bloom;
    unsigned long state_page, state_bytes;
} run_table_t;

struct db_run {
    db_t *db;
    ds_page_store_t store;
    ds_pager_t pager;
    int store_open, pager_open;
    unsigned long holds;
    db_run_head_t head;
    run_table_t *tables;
    size_t table_count;
    unsigned char *checked;         /* pages whose CRC was checked */
    unsigned long pages;
    size_t bytes;
};

struct db_run_writer {
    db_t *db;
    ds_page_store_t store;
    int store_open;
    unsigned char page[RUN_PAGE];
    unsigned long number;           /* the page being filled */
    size_t used;
    run_section_t *section;         /* being written, or NULL */
    size_t entry;
    ds_vec_t keys;                  /* its pages' first keys */
    unsigned long last;
    int any;
    run_table_t *tables, *table;
    size_t table_count, table_capacity;
    size_t stage;                   /* of the table: 0 versions, 1 owners, 2 + k code set k */
    unsigned long owners_hint, last_slot;
};

static void put32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)(v & 255); p[1] = (unsigned char)((v >> 8) & 255);
    p[2] = (unsigned char)((v >> 16) & 255); p[3] = (unsigned char)((v >> 24) & 255);
}

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) |
           ((unsigned long)p[3] << 24);
}

static void put64(unsigned char *p, unsigned long v)
{
    put32(p, v & 0xFFFFFFFFUL);
    put32(p + 4, (v >> 16) >> 16);
}

static unsigned long get64(const unsigned char *p)
{
    return get32(p) | ((get32(p + 4) << 16) << 16);
}

static unsigned long mix(unsigned long x)
{
    x ^= x >> 16;
    x *= 0x7FEB352DUL;
    x ^= x >> 15;
    x *= 0x846CA68BUL;
    x ^= x >> 16;
    return x;
}

static unsigned long bloom_bit(unsigned long bits, unsigned long key, int i)
{
    unsigned long a, b;
    a = mix(key);
    b = mix(key ^ 0x9E3779B9UL ^ (key >> 16 >> 16)) | 1UL;
    return (a + (unsigned long)i * b) & (bits - 1);
}

static db_status_t run_io(db_t *db, ds_status_t rc)
{
    if (rc == DS_ERR_ALLOC) return db_alloc_error(db);
    if (rc == DS_ERR_INVALID) return db_fail(db, DB_CORRUPT, 0, "invalid run page");
    return db_fail(db, DB_IO, 0, "run file I/O failed");
}

/* fd's pages, sealed under the store's keys when it has them. */
static db_status_t run_store(db_t *db, int fd, ds_page_store_t *store)
{
    ds_page_store_t inner;
    ds_status_t rc;
    db_status_t status;
    if (!db_store_keys(db)) {
        rc = ds_page_store_posix_fd(store, fd, RUN_PAGE, &db->context);
        if (rc != DS_OK) { (void)close(fd); return run_io(db, rc); }
        return DB_OK;
    }
    rc = ds_page_store_posix_fd(&inner, fd, DB_CIPHER_PAGE, &db->context);
    if (rc != DS_OK) { (void)close(fd); return run_io(db, rc); }
    status = db_cipher_store(db, store, &inner, db_store_keys(db), DB_MEMBER_RUN);
    if (status != DB_OK) ds_page_store_close(&inner);
    return status;
}

static void table_free(db_t *db, run_table_t *t)
{
    size_t i;
    db_free(db, t->versions.first_keys);
    db_free(db, t->owners.first_keys);
    for (i = 0; t->codes && i < t->code_sets; i++) db_free(db, t->codes[i].first_keys);
    db_free(db, t->codes);
    db_free(db, t->bitmap);
    db_free(db, t->bloom);
}

/* ---- writing ---- */

static db_status_t write_page(db_run_writer_t *w)
{
    ds_status_t rc;
    memset(w->page + w->used, 0, RUN_ROOM - w->used);
    put32(w->page + RUN_ROOM, db_crc32(0, w->page, RUN_ROOM));
    rc = ds_page_store_write(&w->store, w->number, w->page);
    if (rc != DS_OK) return run_io(w->db, rc);
    w->number++;
    w->used = 0;
    return DB_OK;
}

db_status_t db_run_create(db_t *db, int fd, db_run_writer_t **out)
{
    db_run_writer_t *w;
    db_status_t status;
    *out = NULL;
    w = (db_run_writer_t *)db_calloc(db, 1, sizeof(*w));
    if (!w) { (void)close(fd); return db_alloc_error(db); }
    w->db = db;
    ds_vec_init(&w->keys, sizeof(unsigned long), &db->context);
    status = run_store(db, fd, &w->store);
    if (status != DB_OK) { ds_vec_destroy(&w->keys); db_free(db, w); return status; }
    w->store_open = 1;
    /* Page 0, the head, is written last. */
    status = write_page(w);
    if (status != DB_OK) { db_run_close_writer(w); return status; }
    *out = w;
    return DB_OK;
}

/* The section being written ends at a page's end. */
static db_status_t end_section(db_run_writer_t *w)
{
    db_status_t status;
    run_section_t *s;
    s = w->section;
    if (!s) return DB_OK;
    status = w->used ? write_page(w) : DB_OK;
    if (status != DB_OK) return status;
    s->pages = w->number - s->first_page;
    if (s->pages != ds_vec_size(&w->keys) && s->count) return db_fail(w->db, DB_STATE, 0, "run section misplaced");
    if (s->pages) {
        s->first_keys = (unsigned long *)db_alloc(w->db, s->pages * sizeof(unsigned long));
        if (!s->first_keys) return db_alloc_error(w->db);
        memcpy(s->first_keys, ds_vec_data(&w->keys), s->pages * sizeof(unsigned long));
    }
    ds_vec_clear(&w->keys);
    w->section = NULL;
    return DB_OK;
}

static db_status_t start_section(db_run_writer_t *w, run_section_t *s, size_t entry)
{
    db_status_t status;
    status = end_section(w);
    if (status != DB_OK) return status;
    if (w->used) {
        status = write_page(w);
        if (status != DB_OK) return status;
    }
    memset(s, 0, sizeof(*s));
    s->first_page = w->number;
    w->section = s;
    w->entry = entry;
    w->any = 0;
    return DB_OK;
}

static db_status_t put_entry(db_run_writer_t *w, unsigned long key, const unsigned char *bytes)
{
    db_status_t status;
    if (w->any && key <= w->last) return db_fail(w->db, DB_STATE, 0, "run entries out of order");
    if (w->used + w->entry > RUN_ROOM) {
        status = write_page(w);
        if (status != DB_OK) return status;
    }
    if (!w->used && ds_vec_push(&w->keys, &key) != DS_OK) return db_alloc_error(w->db);
    memcpy(w->page + w->used, bytes, w->entry);
    w->used += w->entry;
    w->section->count++;
    w->last = key;
    w->any = 1;
    return DB_OK;
}

/* Bytes into pages of their own: a raw section. */
static db_status_t put_raw(db_run_writer_t *w, const unsigned char *bytes, size_t size, unsigned long *first)
{
    db_status_t status;
    size_t n;
    status = end_section(w);
    if (status == DB_OK && w->used) status = write_page(w);
    if (status != DB_OK) return status;
    *first = w->number;
    while (size) {
        n = size < RUN_ROOM ? size : RUN_ROOM;
        memcpy(w->page, bytes, n);
        w->used = n;
        status = write_page(w);
        if (status != DB_OK) return status;
        bytes += n;
        size -= n;
    }
    return DB_OK;
}

static db_status_t start_owners(db_run_writer_t *w);

/* The table's sections up to stage, each in its place (an empty one too). */
static db_status_t advance(db_run_writer_t *w, size_t stage)
{
    run_table_t *t;
    db_status_t status;
    t = w->table;
    status = DB_OK;
    while (status == DB_OK && w->stage < stage) {
        w->stage++;
        if (w->stage == 1) status = start_owners(w);
        else if (w->stage - 2 < t->code_sets) status = start_section(w, &t->codes[w->stage - 2], CODE_BYTES);
        else status = end_section(w);
    }
    return status;
}

/* The table's bitmap and filter, once its sections are written. */
static db_status_t end_table(db_run_writer_t *w)
{
    run_table_t *t;
    db_status_t status;
    t = w->table;
    if (!t) return DB_OK;
    status = advance(w, 2 + t->code_sets);
    if (status == DB_OK) status = end_section(w);
    /* The bitmap up to the last slot's byte. */
    if (t->versions.count) t->bitmap_bytes = (w->last_slot - t->slot_base) / 8 + 1;
    else t->bitmap_bytes = 0;
    if (status == DB_OK && t->bitmap_bytes) status = put_raw(w, t->bitmap, t->bitmap_bytes, &t->bitmap_page);
    if (status == DB_OK && t->bloom_bytes) status = put_raw(w, t->bloom, t->bloom_bytes, &t->bloom_page);
    w->table = NULL;
    return status;
}

db_status_t db_run_table(db_run_writer_t *w, const char *name, size_t code_sets, int coded)
{
    run_table_t *t;
    db_status_t status;
    status = end_table(w);
    if (status != DB_OK) return status;
    if (strlen(name) >= sizeof(t->name)) return db_fail(w->db, DB_LIMIT, 0, "table name too long for a run");
    if (w->table_count == w->table_capacity) {
        size_t n;
        run_table_t *grown;
        n = w->table_capacity ? w->table_capacity * 2 : 8;
        grown = (run_table_t *)db_calloc(w->db, n, sizeof(*grown));
        if (!grown) return db_alloc_error(w->db);
        if (w->table_count) memcpy(grown, w->tables, w->table_count * sizeof(*grown));
        db_free(w->db, w->tables);
        w->tables = grown;
        w->table_capacity = n;
    }
    t = &w->tables[w->table_count++];
    memset(t, 0, sizeof(*t));
    strcpy(t->name, name);
    t->code_sets = code_sets;
    t->coded = coded;
    if (code_sets) {
        t->codes = (run_section_t *)db_calloc(w->db, code_sets, sizeof(run_section_t));
        if (!t->codes) return db_alloc_error(w->db);
    }
    w->table = t;
    w->stage = 0;
    w->owners_hint = 0;
    return start_section(w, &t->versions, VERSION_BYTES);
}

db_status_t db_run_version(db_run_writer_t *w, unsigned long slot, const live_version_t *x)
{
    unsigned char e[VERSION_BYTES];
    run_table_t *t;
    unsigned long bit;
    db_status_t status;
    t = w->table;
    if (!t || w->stage != 0) return db_fail(w->db, DB_STATE, 0, "run version out of place");
    put64(e, slot);
    put64(e + 8, x->key);
    put32(e + 16, (unsigned long)x->page);
    put32(e + 20, (unsigned long)x->offset);
    put32(e + 24, (unsigned long)x->id);
    put32(e + 28, (unsigned long)x->edited);
    status = put_entry(w, slot, e);
    if (status != DB_OK) return status;
    if (x->edited) t->edited++;
    /* Versions come in slot order: the bitmap starts at the first. */
    if (t->versions.count == 1) t->slot_base = slot;
    w->last_slot = slot;
    bit = slot - t->slot_base;
    if (bit / 8 >= t->bitmap_bytes) {
        unsigned long want;
        unsigned char *grown;
        want = t->bitmap_bytes ? t->bitmap_bytes * 2 : 4096;
        while (bit / 8 >= want) want *= 2;
        grown = (unsigned char *)db_calloc(w->db, want, 1);
        if (!grown) return db_alloc_error(w->db);
        if (t->bitmap_bytes) memcpy(grown, t->bitmap, t->bitmap_bytes);
        db_free(w->db, t->bitmap);
        t->bitmap = grown;
        t->bitmap_bytes = want;
    }
    t->bitmap[bit / 8] |= (unsigned char)(1u << (bit % 8));
    return DB_OK;
}

/* The owners' section, its filter sized for hint keys. */
static db_status_t start_owners(db_run_writer_t *w)
{
    run_table_t *t;
    unsigned long want, size;
    db_status_t status;
    t = w->table;
    status = start_section(w, &t->owners, OWNER_BYTES);
    if (status != DB_OK) return status;
    want = w->owners_hint > BLOOM_MAX_BITS / BLOOM_BITS_PER_KEY ? BLOOM_MAX_BITS : w->owners_hint * BLOOM_BITS_PER_KEY;
    for (size = 1024; size < want; size *= 2) {}
    t->bloom = (unsigned char *)db_calloc(w->db, size / 8, 1);
    if (!t->bloom) return db_alloc_error(w->db);
    t->bloom_bytes = size / 8;
    return DB_OK;
}

void db_run_owners_hint(db_run_writer_t *w, unsigned long keys)
{
    w->owners_hint = keys;
}

db_status_t db_run_owner(db_run_writer_t *w, unsigned long key, unsigned long slot)
{
    unsigned char e[OWNER_BYTES];
    run_table_t *t;
    unsigned long bit;
    db_status_t status;
    int i;
    t = w->table;
    if (!t || w->stage > 1) return db_fail(w->db, DB_STATE, 0, "run owner out of place");
    status = advance(w, 1);
    if (status != DB_OK) return status;
    put64(e, key);
    put64(e + 8, slot);
    status = put_entry(w, key, e);
    if (status != DB_OK) return status;
    for (i = 0; i < BLOOM_PROBES; i++) {
        bit = bloom_bit(t->bloom_bytes * 8, key, i);
        t->bloom[bit / 8] |= (unsigned char)(1u << (bit % 8));
    }
    t->bloom_keys++;
    return DB_OK;
}

db_status_t db_run_code(db_run_writer_t *w, size_t set, unsigned long word)
{
    unsigned char e[CODE_BYTES];
    run_table_t *t;
    db_status_t status;
    t = w->table;
    if (!t || set >= t->code_sets || w->stage > 2 + set) return db_fail(w->db, DB_STATE, 0, "run code out of place");
    status = advance(w, 2 + set);
    if (status != DB_OK) return status;
    put64(e, word);
    return put_entry(w, word, e);
}

db_status_t db_run_state(db_run_writer_t *w, const unsigned char *bytes, size_t size)
{
    run_table_t *t;
    db_status_t status;
    t = w->table;
    if (!t) return db_fail(w->db, DB_STATE, 0, "run state out of place");
    status = advance(w, 2 + t->code_sets);
    if (status == DB_OK) status = end_section(w);
    if (status != DB_OK) return status;
    t->state_bytes = size;
    return size ? put_raw(w, bytes, size, &t->state_page) : DB_OK;
}

static db_status_t put_bytes(ds_vec_t *v, const void *bytes, size_t n, db_t *db)
{
    size_t at;
    at = ds_vec_size(v);
    if (ds_vec_resize(v, at + n, NULL) != DS_OK) return db_alloc_error(db);
    memcpy((unsigned char *)ds_vec_data(v) + at, bytes, n);
    return DB_OK;
}

static db_status_t put_word(ds_vec_t *v, unsigned long word, db_t *db)
{
    unsigned char b[8];
    put64(b, word);
    return put_bytes(v, b, 8, db);
}

static db_status_t put_section(ds_vec_t *v, const run_section_t *s, db_t *db)
{
    db_status_t status;
    unsigned long i;
    status = put_word(v, s->first_page, db);
    if (status == DB_OK) status = put_word(v, s->pages, db);
    if (status == DB_OK) status = put_word(v, s->count, db);
    for (i = 0; status == DB_OK && i < s->pages; i++) status = put_word(v, s->first_keys[i], db);
    return status;
}

db_status_t db_run_finish(db_run_writer_t *w, const db_run_head_t *head)
{
    ds_vec_t dir;
    db_status_t status;
    unsigned long first, i;
    size_t k;
    ds_status_t rc;
    run_table_t *t;
    status = end_table(w);
    if (status != DB_OK) return status;
    ds_vec_init(&dir, 1, &w->db->context);
    for (k = 0; status == DB_OK && k < w->table_count; k++) {
        t = &w->tables[k];
        status = put_word(&dir, strlen(t->name), w->db);
        if (status == DB_OK) status = put_bytes(&dir, t->name, strlen(t->name), w->db);
        if (status == DB_OK) status = put_word(&dir, t->code_sets, w->db);
        if (status == DB_OK) status = put_word(&dir, (unsigned long)t->coded, w->db);
        if (status == DB_OK) status = put_word(&dir, t->edited, w->db);
        if (status == DB_OK) status = put_section(&dir, &t->versions, w->db);
        if (status == DB_OK) status = put_section(&dir, &t->owners, w->db);
        for (i = 0; status == DB_OK && i < t->code_sets; i++) status = put_section(&dir, &t->codes[i], w->db);
        if (status == DB_OK) status = put_word(&dir, t->bitmap_page, w->db);
        if (status == DB_OK) status = put_word(&dir, t->bitmap_bytes, w->db);
        if (status == DB_OK) status = put_word(&dir, t->slot_base, w->db);
        if (status == DB_OK) status = put_word(&dir, t->bloom_page, w->db);
        if (status == DB_OK) status = put_word(&dir, t->bloom_bytes, w->db);
        if (status == DB_OK) status = put_word(&dir, t->bloom_keys, w->db);
        if (status == DB_OK) status = put_word(&dir, t->state_page, w->db);
        if (status == DB_OK) status = put_word(&dir, t->state_bytes, w->db);
    }
    first = 0;
    if (status == DB_OK) status = put_raw(w, (const unsigned char *)ds_vec_data(&dir), ds_vec_size(&dir), &first);
    if (status == DB_OK) {
        unsigned char *p;
        p = w->page;
        memset(p, 0, RUN_PAGE);
        memcpy(p, "DSRN", 4);
        put32(p + 4, RUN_VERSION);
        put32(p + 8, RUN_PAGE);
        put32(p + 12, (unsigned long)w->table_count);
        put64(p + 16, head->id);
        put64(p + 24, head->generation);
        put64(p + 32, head->serial);
        put64(p + 40, head->end_page);
        put64(p + 48, head->end_offset);
        put64(p + 56, first);
        put64(p + 64, (unsigned long)ds_vec_size(&dir));
        for (i = 0; i < 8; i++) put64(p + HEAD_STATS + 8 * i, head->stats[i]);
        memcpy(p + HEAD_INSTANCE, head->instance, 16);
        put64(p + HEAD_INSTANCE + 16, head->logged);
        put32(p + RUN_ROOM, db_crc32(0, p, RUN_ROOM));
        rc = ds_page_store_write(&w->store, 0, p);
        if (rc == DS_OK) rc = ds_page_store_sync(&w->store);
        if (rc != DS_OK) status = run_io(w->db, rc);
    }
    ds_vec_destroy(&dir);
    return status;
}

void db_run_close_writer(db_run_writer_t *w)
{
    size_t k;
    if (!w) return;
    for (k = 0; k < w->table_count; k++) table_free(w->db, &w->tables[k]);
    db_free(w->db, w->tables);
    ds_vec_destroy(&w->keys);
    if (w->store_open) ds_page_store_close(&w->store);
    db_free(w->db, w);
}

/* ---- reading ---- */

static db_status_t get_page(db_run_t *r, unsigned long page, const unsigned char **out)
{
    void *data;
    ds_status_t rc;
    if (page >= r->pages) return db_fail(r->db, DB_CORRUPT, 0, "run page out of range");
    rc = ds_pager_get(&r->pager, page, &data);
    if (rc != DS_OK) return run_io(r->db, rc);
    if (!((r->checked[page / 8] >> (page % 8)) & 1)) {
        const unsigned char *p;
        p = (const unsigned char *)data;
        if (get32(p + RUN_ROOM) != db_crc32(0, p, RUN_ROOM)) {
            (void)ds_pager_unpin(&r->pager, page);
            return db_fail(r->db, DB_CORRUPT, 0, "damaged run page");
        }
        r->checked[page / 8] |= (unsigned char)(1u << (page % 8));
    }
    *out = (const unsigned char *)data;
    return DB_OK;
}

static void put_page(db_run_t *r, unsigned long page)
{
    (void)ds_pager_unpin(&r->pager, page);
}

static db_status_t read_raw(db_run_t *r, unsigned long first, unsigned long size, unsigned char *out)
{
    const unsigned char *p;
    db_status_t status;
    unsigned long n;
    while (size) {
        status = get_page(r, first, &p);
        if (status != DB_OK) return status;
        n = size < RUN_ROOM ? size : RUN_ROOM;
        memcpy(out, p, n);
        put_page(r, first);
        out += n;
        size -= n;
        first++;
    }
    return DB_OK;
}

typedef struct dir_reader {
    const unsigned char *at, *end;
    int ok;
} dir_reader_t;

static unsigned long dir_word(dir_reader_t *d)
{
    unsigned long v;
    if (!d->ok || d->end - d->at < 8) { d->ok = 0; return 0; }
    v = get64(d->at);
    d->at += 8;
    return v;
}

static int dir_section(db_run_t *r, dir_reader_t *d, run_section_t *s, size_t entry)
{
    unsigned long i, per;
    s->first_page = dir_word(d);
    s->pages = dir_word(d);
    s->count = dir_word(d);
    per = RUN_ROOM / entry;
    if (!d->ok || s->pages > r->pages || s->first_page > r->pages - s->pages ||
        s->pages != (s->count + per - 1) / per || (unsigned long)(d->end - d->at) / 8 < s->pages) return 0;
    if (s->pages) {
        s->first_keys = (unsigned long *)db_alloc(r->db, s->pages * sizeof(unsigned long));
        if (!s->first_keys) return -1;
        r->bytes += s->pages * sizeof(unsigned long);
    }
    for (i = 0; i < s->pages; i++) {
        s->first_keys[i] = dir_word(d);
        if (i && s->first_keys[i] <= s->first_keys[i - 1]) return 0;
    }
    return d->ok;
}

static db_status_t read_directory(db_run_t *r, unsigned long first, unsigned long size)
{
    unsigned char *bytes;
    dir_reader_t d;
    db_status_t status;
    size_t k;
    unsigned long i, n;
    int ok;
    if (size > (unsigned long)DB_NONE / 2 || first >= r->pages || (size + RUN_ROOM - 1) / RUN_ROOM > r->pages - first)
        return db_fail(r->db, DB_CORRUPT, 0, "invalid run directory");
    bytes = (unsigned char *)db_alloc(r->db, size ? size : 1);
    if (!bytes) return db_alloc_error(r->db);
    status = read_raw(r, first, size, bytes);
    d.at = bytes;
    d.end = bytes + size;
    d.ok = status == DB_OK;
    ok = 1;
    for (k = 0; d.ok && ok > 0 && k < r->table_count; k++) {
        run_table_t *t;
        t = &r->tables[k];
        n = dir_word(&d);
        if (!d.ok || n == 0 || n >= sizeof(t->name) || (unsigned long)(d.end - d.at) < n) { ok = 0; break; }
        memcpy(t->name, d.at, n);
        t->name[n] = '\0';
        d.at += n;
        t->code_sets = (size_t)dir_word(&d);
        t->coded = dir_word(&d) != 0;
        t->edited = dir_word(&d);
        if (!d.ok || t->code_sets > DB_MAX_COLUMNS) { ok = 0; break; }
        ok = dir_section(r, &d, &t->versions, VERSION_BYTES);
        if (ok > 0) ok = dir_section(r, &d, &t->owners, OWNER_BYTES);
        if (ok > 0 && t->code_sets) {
            t->codes = (run_section_t *)db_calloc(r->db, t->code_sets, sizeof(run_section_t));
            if (!t->codes) ok = -1;
        }
        for (i = 0; ok > 0 && i < t->code_sets; i++) ok = dir_section(r, &d, &t->codes[i], CODE_BYTES);
        if (ok <= 0) break;
        t->bitmap_page = dir_word(&d);
        t->bitmap_bytes = dir_word(&d);
        t->slot_base = dir_word(&d);
        t->bloom_page = dir_word(&d);
        t->bloom_bytes = dir_word(&d);
        t->bloom_keys = dir_word(&d);
        t->state_page = dir_word(&d);
        t->state_bytes = dir_word(&d);
        if (!d.ok || t->bitmap_bytes > (unsigned long)DB_NONE / 2 || t->bloom_bytes > BLOOM_MAX_BITS / 8 ||
            (t->bloom_bytes & (t->bloom_bytes - 1)) || (t->owners.count && !t->bloom_bytes) ||
            t->state_bytes > (unsigned long)DB_NONE / 2) { ok = 0; break; }
        if (t->bitmap_bytes) {
            t->bitmap = (unsigned char *)db_alloc(r->db, t->bitmap_bytes);
            if (!t->bitmap) { ok = -1; break; }
            r->bytes += t->bitmap_bytes;
            status = read_raw(r, t->bitmap_page, t->bitmap_bytes, t->bitmap);
            if (status != DB_OK) { d.ok = 0; break; }
        }
        if (t->bloom_bytes) {
            t->bloom = (unsigned char *)db_alloc(r->db, t->bloom_bytes);
            if (!t->bloom) { ok = -1; break; }
            r->bytes += t->bloom_bytes;
            status = read_raw(r, t->bloom_page, t->bloom_bytes, t->bloom);
            if (status != DB_OK) { d.ok = 0; break; }
        }
    }
    db_free(r->db, bytes);
    if (ok < 0) return db_alloc_error(r->db);
    if (status != DB_OK) return status;
    if (!d.ok || !ok || d.at != d.end) return db_fail(r->db, DB_CORRUPT, 0, "invalid run directory");
    return DB_OK;
}

static void run_free(db_run_t *r)
{
    size_t k;
    db_t *db;
    db = r->db;
    for (k = 0; r->tables && k < r->table_count; k++) table_free(db, &r->tables[k]);
    db_free(db, r->tables);
    db_free(db, r->checked);
    if (r->pager_open) ds_pager_discard(&r->pager);
    if (r->store_open) ds_page_store_close(&r->store);
    db_free(db, r);
}

db_status_t db_run_open(db_t *db, int fd, db_run_t **out)
{
    db_run_t *r;
    const unsigned char *p;
    db_status_t status;
    ds_status_t rc;
    unsigned long first, size, i;
    *out = NULL;
    r = (db_run_t *)db_calloc(db, 1, sizeof(*r));
    if (!r) { (void)close(fd); return db_alloc_error(db); }
    r->db = db;
    r->holds = 1;
    status = run_store(db, fd, &r->store);
    if (status != DB_OK) { db_free(db, r); return status; }
    r->store_open = 1;
    r->pages = ds_page_store_count(&r->store);
    rc = ds_pager_init(&r->pager, &r->store, RUN_FRAMES, NULL, &db->context);
    if (rc != DS_OK) { run_free(r); return run_io(db, rc); }
    r->pager_open = 1;
    r->checked = (unsigned char *)db_calloc(db, r->pages / 8 + 1, 1);
    if (!r->checked) { run_free(r); return db_alloc_error(db); }
    if (!r->pages) { run_free(r); return db_fail(db, DB_CORRUPT, 0, "empty run file"); }
    status = get_page(r, 0, &p);
    if (status != DB_OK) { run_free(r); return status; }
    if (memcmp(p, "DSRN", 4) || get32(p + 4) != RUN_VERSION || get32(p + 8) != RUN_PAGE) {
        put_page(r, 0);
        run_free(r);
        return db_fail(db, DB_CORRUPT, 0, "not a run file");
    }
    r->table_count = (size_t)get32(p + 12);
    r->head.id = get64(p + 16);
    r->head.generation = get64(p + 24);
    r->head.serial = get64(p + 32);
    r->head.end_page = get64(p + 40);
    r->head.end_offset = get64(p + 48);
    first = get64(p + 56);
    size = get64(p + 64);
    for (i = 0; i < 8; i++) r->head.stats[i] = get64(p + HEAD_STATS + 8 * i);
    memcpy(r->head.instance, p + HEAD_INSTANCE, 16);
    r->head.instance[16] = '\0';
    r->head.logged = get64(p + HEAD_INSTANCE + 16);
    put_page(r, 0);
    if (r->table_count > 65536) { run_free(r); return db_fail(db, DB_CORRUPT, 0, "invalid run head"); }
    if (r->table_count) {
        r->tables = (run_table_t *)db_calloc(db, r->table_count, sizeof(run_table_t));
        if (!r->tables) { run_free(r); return db_alloc_error(db); }
    }
    status = read_directory(r, first, size);
    if (status != DB_OK) { run_free(r); return status; }
    *out = r;
    return DB_OK;
}

void db_run_hold(db_run_t *r)
{
    r->holds++;
}

void db_run_release(db_run_t *r)
{
    if (r && !--r->holds) run_free(r);
}

const db_run_head_t *db_run_head(const db_run_t *r)
{
    return &r->head;
}

long db_run_find(const db_run_t *r, const char *name)
{
    size_t k;
    for (k = 0; k < r->table_count; k++)
        if (!strcmp(r->tables[k].name, name)) return (long)k;
    return -1;
}

unsigned long db_run_versions(const db_run_t *r, size_t table)
{
    return r->tables[table].versions.count;
}

unsigned long db_run_edited(const db_run_t *r, size_t table)
{
    return r->tables[table].edited;
}

unsigned long db_run_owners(const db_run_t *r, size_t table)
{
    return r->tables[table].owners.count;
}

size_t db_run_code_sets(const db_run_t *r, size_t table)
{
    return r->tables[table].code_sets;
}

int db_run_coded(const db_run_t *r, size_t table)
{
    return r->tables[table].coded;
}

size_t db_run_bytes(const db_run_t *r)
{
    return r->bytes;
}

unsigned long db_run_size(const db_run_t *r)
{
    unsigned long n;
    size_t k;
    for (k = 0, n = 0; k < r->table_count; k++) n += r->tables[k].versions.count + r->tables[k].owners.count;
    return n;
}

int db_run_may_version(const db_run_t *r, size_t table, unsigned long slot)
{
    const run_table_t *t;
    unsigned long bit;
    t = &r->tables[table];
    if (!t->versions.count || slot < t->slot_base) return 0;
    bit = slot - t->slot_base;
    return bit / 8 < t->bitmap_bytes && (t->bitmap[bit / 8] >> (bit % 8)) & 1;
}

int db_run_may_owner(const db_run_t *r, size_t table, unsigned long key)
{
    const run_table_t *t;
    unsigned long bit;
    int i;
    t = &r->tables[table];
    if (!t->owners.count) return 0;
    for (i = 0; i < BLOOM_PROBES; i++) {
        bit = bloom_bit(t->bloom_bytes * 8, key, i);
        if (!((t->bloom[bit / 8] >> (bit % 8)) & 1)) return 0;
    }
    return 1;
}

/* The page of a section that may hold key: the last whose first key is
 * at most key; -1 when key is below them all. */
static long section_page(const run_section_t *s, unsigned long key)
{
    unsigned long lo, hi, mid;
    lo = 0;
    hi = s->pages;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (s->first_keys[mid] <= key) lo = mid + 1;
        else hi = mid;
    }
    return (long)lo - 1;
}

static unsigned long page_entries(const run_section_t *s, unsigned long page, size_t entry)
{
    unsigned long per, rest;
    per = RUN_ROOM / entry;
    rest = s->count - page * per;
    return rest < per ? rest : per;
}

/* In a page of n entries, the first whose key is at least key (n: none). */
static unsigned long page_lower(const unsigned char *p, unsigned long n, size_t entry, unsigned long key)
{
    unsigned long lo, hi, mid;
    lo = 0;
    hi = n;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (get64(p + mid * entry) < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static db_status_t find_entry(db_run_t *r, const run_section_t *s, size_t entry, unsigned long key,
                              unsigned char *out)
{
    const unsigned char *p;
    unsigned long page, n, at;
    long found;
    db_status_t status;
    found = section_page(s, key);
    if (found < 0) return DB_DONE;
    page = (unsigned long)found;
    status = get_page(r, s->first_page + page, &p);
    if (status != DB_OK) return status;
    n = page_entries(s, page, entry);
    at = page_lower(p, n, entry, key);
    status = at < n && get64(p + at * entry) == key ? DB_ROW : DB_DONE;
    if (status == DB_ROW) memcpy(out, p + at * entry, entry);
    put_page(r, s->first_page + page);
    return status;
}

static void decode_version(const unsigned char *e, live_version_t *out)
{
    out->key = get64(e + 8);
    out->page = (live_u32_t)get32(e + 16);
    out->offset = (live_u32_t)get32(e + 20);
    out->id = (live_u32_t)get32(e + 24);
    out->edited = (live_u32_t)get32(e + 28);
}

db_status_t db_run_get_version(db_run_t *r, size_t table, unsigned long slot, live_version_t *out)
{
    unsigned char e[VERSION_BYTES];
    db_status_t status;
    if (!db_run_may_version(r, table, slot)) return DB_DONE;
    status = find_entry(r, &r->tables[table].versions, VERSION_BYTES, slot, e);
    if (status == DB_ROW) decode_version(e, out);
    return status;
}

db_status_t db_run_get_owner(db_run_t *r, size_t table, unsigned long key, unsigned long *slot)
{
    unsigned char e[OWNER_BYTES];
    db_status_t status;
    if (!db_run_may_owner(r, table, key)) return DB_DONE;
    status = find_entry(r, &r->tables[table].owners, OWNER_BYTES, key, e);
    if (status == DB_ROW) *slot = get64(e + 8);
    return status;
}

db_status_t db_run_near_owner(db_run_t *r, size_t table, unsigned long key, int reverse, unsigned long *found,
                              unsigned long *slot)
{
    const run_section_t *s;
    const unsigned char *p;
    unsigned long page, n, at;
    long where;
    db_status_t status;
    s = &r->tables[table].owners;
    if (!s->count) return DB_DONE;
    where = section_page(s, key);
    if (reverse) {
        if (where < 0) return DB_DONE;
        page = (unsigned long)where;
        status = get_page(r, s->first_page + page, &p);
        if (status != DB_OK) return status;
        n = page_entries(s, page, OWNER_BYTES);
        at = page_lower(p, n, OWNER_BYTES, key);
        /* The first key of the page is at most key: an entry at or below. */
        if (at == n || get64(p + at * OWNER_BYTES) != key) at--;
        *found = get64(p + at * OWNER_BYTES);
        *slot = get64(p + at * OWNER_BYTES + 8);
        put_page(r, s->first_page + page);
        return DB_ROW;
    }
    page = where < 0 ? 0 : (unsigned long)where;
    for (; page < s->pages; page++) {
        status = get_page(r, s->first_page + page, &p);
        if (status != DB_OK) return status;
        n = page_entries(s, page, OWNER_BYTES);
        at = page_lower(p, n, OWNER_BYTES, key);
        if (at < n) {
            *found = get64(p + at * OWNER_BYTES);
            *slot = get64(p + at * OWNER_BYTES + 8);
            put_page(r, s->first_page + page);
            return DB_ROW;
        }
        put_page(r, s->first_page + page);
    }
    return DB_DONE;
}

db_status_t db_run_code_slots(db_run_t *r, size_t table, size_t set, unsigned long lo, unsigned long hi,
                              unsigned long **slots, size_t *count, size_t *capacity)
{
    const run_section_t *s;
    const unsigned char *p;
    unsigned long page, n, at, word;
    long where;
    db_status_t status;
    if (set >= r->tables[table].code_sets) return DB_OK;
    s = &r->tables[table].codes[set];
    if (!s->count || lo > hi) return DB_OK;
    where = section_page(s, lo);
    for (page = where < 0 ? 0 : (unsigned long)where; page < s->pages; page++) {
        if (s->first_keys[page] > hi) break;
        status = get_page(r, s->first_page + page, &p);
        if (status != DB_OK) return status;
        n = page_entries(s, page, CODE_BYTES);
        for (at = page_lower(p, n, CODE_BYTES, lo); at < n; at++) {
            word = get64(p + at * CODE_BYTES);
            if (word > hi) break;
            if (*count == *capacity) {
                size_t grown;
                unsigned long *more;
                grown = *capacity ? *capacity * 2 : 64;
                more = (unsigned long *)db_alloc(r->db, grown * sizeof(unsigned long));
                if (!more) { put_page(r, s->first_page + page); return db_alloc_error(r->db); }
                if (*count) memcpy(more, *slots, *count * sizeof(unsigned long));
                db_free(r->db, *slots);
                *slots = more;
                *capacity = grown;
            }
            (*slots)[(*count)++] = word & 0xFFFFFFFFUL;
        }
        put_page(r, s->first_page + page);
        if (at < n) break;
    }
    return DB_OK;
}

db_status_t db_run_read_state(db_run_t *r, size_t table, unsigned char **bytes, size_t *size)
{
    const run_table_t *t;
    db_status_t status;
    t = &r->tables[table];
    *bytes = NULL;
    *size = 0;
    if (!t->state_bytes) return DB_OK;
    *bytes = (unsigned char *)db_alloc(r->db, t->state_bytes);
    if (!*bytes) return db_alloc_error(r->db);
    status = read_raw(r, t->state_page, t->state_bytes, *bytes);
    if (status != DB_OK) { db_free(r->db, *bytes); *bytes = NULL; return status; }
    *size = (size_t)t->state_bytes;
    return DB_OK;
}

db_status_t db_run_cursor_start(db_run_cursor_t *c, db_run_t *r, size_t table, int kind, size_t set)
{
    memset(c, 0, sizeof(*c));
    c->run = r;
    c->table = table;
    c->section = kind == DB_RUN_CODES ? 2 + set : (size_t)kind;
    if (kind == DB_RUN_CODES && set >= r->tables[table].code_sets) return DB_OK;
    c->count = kind == DB_RUN_VERSIONS ? r->tables[table].versions.count :
               kind == DB_RUN_OWNERS ? r->tables[table].owners.count : r->tables[table].codes[set].count;
    c->at = 0;
    return db_run_cursor_next(c);
}

/* The next entry (the first, after start): valid, key and words. */
db_status_t db_run_cursor_next(db_run_cursor_t *c)
{
    const run_section_t *s;
    const run_table_t *t;
    const unsigned char *p;
    unsigned long per, page;
    size_t entry;
    db_status_t status;
    t = &c->run->tables[c->table];
    c->valid = 0;
    if (c->at >= c->count) return DB_OK;
    s = c->section == 0 ? &t->versions : c->section == 1 ? &t->owners : &t->codes[c->section - 2];
    entry = c->section == 0 ? VERSION_BYTES : c->section == 1 ? OWNER_BYTES : CODE_BYTES;
    per = RUN_ROOM / entry;
    page = c->at / per;
    status = get_page(c->run, s->first_page + page, &p);
    if (status != DB_OK) return status;
    p += (c->at % per) * entry;
    c->key = get64(p);
    if (entry >= 16) c->words[0] = get64(p + 8);
    if (entry == VERSION_BYTES) {
        c->words[1] = get32(p + 16);
        c->words[2] = get32(p + 20);
        c->words[3] = get32(p + 24) | ((get32(p + 28) << 16) << 16);
    }
    put_page(c->run, s->first_page + page);
    c->at++;
    c->valid = 1;
    return DB_OK;
}

void db_run_cursor_version(const db_run_cursor_t *c, live_version_t *out)
{
    out->key = c->words[0];
    out->page = (live_u32_t)c->words[1];
    out->offset = (live_u32_t)c->words[2];
    out->id = (live_u32_t)(c->words[3] & 0xFFFFFFFFUL);
    out->edited = (live_u32_t)((c->words[3] >> 16) >> 16);
}
