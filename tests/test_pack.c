/* Compressed pages (src/pack.c) against a model: random writes of pages
 * that compress, that do not, and of zeros, truncations that shrink and
 * grow, syncs, reopenings; then crashes of every kind (DSA's fault store)
 * at random points, a failing write or sync in the middle of a sync, and
 * after each the store reopened as of one sync or the next. */
#include "pack.h"
#include <dsa/structures/fault_store.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "test_pack.c:%d: %s\n", __LINE__, #x); \
    exit(EXIT_FAILURE); } } while (0)
#define PAGES 300

/* A store passed through without being owned (wal_crash.c's). */
static ds_status_t borrow_read(void *impl, unsigned long page, void *buf)
{
    return ds_page_store_read((ds_page_store_t *)impl, page, buf);
}
static ds_status_t borrow_write(void *impl, unsigned long page, const void *buf)
{
    return ds_page_store_write((ds_page_store_t *)impl, page, buf);
}
static ds_status_t borrow_sync(void *impl) { return ds_page_store_sync((ds_page_store_t *)impl); }
static unsigned long borrow_count(const void *impl) { return ds_page_store_count((const ds_page_store_t *)impl); }
static ds_status_t borrow_truncate(void *impl, unsigned long pages)
{
    return ds_page_store_truncate((ds_page_store_t *)impl, pages);
}
static void borrow_close(void *impl) { (void)impl; }
static const ds_page_store_ops_t borrow_ops = {
    "borrowed", 0, borrow_read, borrow_write, borrow_sync, borrow_count, borrow_truncate, borrow_close
};

static void borrow(ds_page_store_t *under, ds_page_store_t *out)
{
    out->ops = &borrow_ops;
    out->impl = under;
    out->page_size = under->page_size;
}

static unsigned long state = 12345;

static unsigned long next(unsigned long n)
{
    state = (state * 1103515245UL + 12345UL) & 0x7FFFFFFFUL;
    return (state >> 4) % n;
}

/* A page: rows of short texts and numbers (compresses), noise (does
 * not), zeros, or half of each. */
static void make_page(unsigned char *b, unsigned long page, unsigned long version)
{
    size_t i;
    unsigned long kind;
    kind = next(10);
    for (i = 0; i < DB_PAGE_BYTES; i++) {
        if (kind == 0) b[i] = 0;
        else if (kind == 1 || (kind == 2 && i >= DB_PAGE_BYTES / 2)) b[i] = (unsigned char)next(256);
        else b[i] = (unsigned char)(i % 64 < 12 ? 'a' + (page + version + i / 64) % 26 : (i % 7 ? 0 : page & 255));
    }
}

typedef struct model {
    unsigned char page[PAGES][DB_PAGE_BYTES];
    unsigned long count;
} model_t;

static model_t now, synced, previous;

static void agree(ds_page_store_t *s, const model_t *m)
{
    unsigned char b[DB_PAGE_BYTES];
    unsigned long p;
    CHECK(ds_page_store_count(s) == m->count);
    for (p = 0; p < m->count; p++) {
        CHECK(ds_page_store_read(s, p, b) == DS_OK);
        CHECK(!memcmp(b, m->page[p], DB_PAGE_BYTES));
    }
}

static int same(ds_page_store_t *s, const model_t *m)
{
    unsigned char b[DB_PAGE_BYTES];
    unsigned long p;
    if (ds_page_store_count(s) != m->count) return 0;
    for (p = 0; p < m->count; p++)
        if (ds_page_store_read(s, p, b) != DS_OK || memcmp(b, m->page[p], DB_PAGE_BYTES)) return 0;
    return 1;
}

/* One random operation on the store and the model. */
static void operate(ds_page_store_t *s, unsigned long version)
{
    unsigned long p, n, kind;
    kind = next(20);
    if (kind < 16) {
        p = next(now.count + 8 < PAGES ? now.count + 8 : PAGES);
        make_page(now.page[p], p, version);
        CHECK(ds_page_store_write(s, p, now.page[p]) == DS_OK);
        if (p >= now.count) {
            for (n = now.count; n < p; n++) memset(now.page[n], 0, DB_PAGE_BYTES);
            now.count = p + 1;
        }
    } else if (kind < 18) {
        n = next(PAGES);
        CHECK(ds_page_store_truncate(s, n) == DS_OK);
        for (p = now.count; p < n; p++) memset(now.page[p], 0, DB_PAGE_BYTES);
        if (n < now.count)
            for (p = n; p < now.count; p++) memset(now.page[p], 0, DB_PAGE_BYTES);
        now.count = n;
    } else {
        CHECK(ds_page_store_sync(s) == DS_OK);
        synced = now;
    }
}

/* A page of a long store, the same each time it is made: zeros, noise
 * or rows, by its number. */
static void long_page(unsigned char *b, unsigned long page)
{
    unsigned long x;
    size_t i;
    x = page * 2654435761UL + 1;
    for (i = 0; i < DB_PAGE_BYTES; i++) {
        x = (x * 1103515245UL + 12345UL) & 0x7FFFFFFFUL;
        if (page % 7 == 0) b[i] = 0;
        else if (page % 7 == 1) b[i] = (unsigned char)(x >> 7);
        else b[i] = (unsigned char)(i % 48 < 10 ? '0' + (page + i / 48) % 10 : (i % 5 ? ' ' : page & 255));
    }
}

#define LONG_PAGES 4500UL

/* A store whose map takes three blocks, read by a reader that keeps it on
 * disk: the same pages and counts as its writer's, and no writes. */
static void lazy_reader(db_t *db)
{
    ds_page_store_t memory, view, store;
    db_pack_stats_t written, read;
    unsigned char b[DB_PAGE_BYTES], want[DB_PAGE_BYTES];
    unsigned long p, i;
    CHECK(ds_page_store_memory(&memory, DB_PACK_BLOCK, &db->context) == DS_OK);
    borrow(&memory, &view);
    CHECK(db_pack_open(db, &store, &view, 1, 0) == DB_OK);
    for (p = 0; p < LONG_PAGES; p++) {
        long_page(b, p);
        CHECK(ds_page_store_write(&store, p, b) == DS_OK);
    }
    /* Some rewritten, after a sync, to leave free space. */
    CHECK(ds_page_store_sync(&store) == DS_OK);
    for (p = 3; p < LONG_PAGES; p += 11) {
        long_page(b, p);
        CHECK(ds_page_store_write(&store, p, b) == DS_OK);
    }
    CHECK(ds_page_store_sync(&store) == DS_OK);
    CHECK(db_pack_stats(&store, &written) && written.pages == LONG_PAGES && written.stored < LONG_PAGES);
    ds_page_store_close(&store);
    borrow(&memory, &view);
    CHECK(db_pack_open(db, &store, &view, 0, 1) == DB_OK);
    CHECK(ds_page_store_count(&store) == LONG_PAGES);
    /* Forward, then at random: map blocks come and go. */
    for (i = 0; i < 2 * LONG_PAGES; i++) {
        p = i < LONG_PAGES ? i : next(LONG_PAGES);
        CHECK(ds_page_store_read(&store, p, b) == DS_OK);
        long_page(want, p);
        CHECK(!memcmp(b, want, DB_PAGE_BYTES));
    }
    CHECK(ds_page_store_read(&store, LONG_PAGES + 5, b) == DS_OK && !b[0] && !memcmp(b, b + 1, DB_PAGE_BYTES - 1));
    CHECK(ds_page_store_write(&store, 1, b) != DS_OK);
    CHECK(ds_page_store_truncate(&store, 1) != DS_OK);
    CHECK(ds_page_store_sync(&store) == DS_OK);
    CHECK(db_pack_stats(&store, &read) && read.pages == written.pages && read.stored == written.stored);
    CHECK(read.raw == written.raw && read.blocks == written.blocks && read.bytes == written.bytes);
    CHECK(read.free == written.free);
    ds_page_store_close(&store);
    /* The writer still finds what it wrote. */
    borrow(&memory, &view);
    CHECK(db_pack_open(db, &store, &view, 0, 0) == DB_OK);
    long_page(want, LONG_PAGES - 1);
    CHECK(ds_page_store_read(&store, LONG_PAGES - 1, b) == DS_OK && !memcmp(b, want, DB_PAGE_BYTES));
    ds_page_store_close(&store);
    ds_page_store_close(&memory);
}

static int fail_nth;

static ds_status_t failing(ds_fault_op_t op, unsigned long page, unsigned long nth, void *user)
{
    (void)page; (void)user; (void)nth;
    if (op == DS_FAULT_READ) return DS_OK;
    return --fail_nth == 0 ? DS_ERR_IO : DS_OK;
}

int main(void)
{
    db_t *db;
    ds_page_store_t memory, fault, view, store;
    db_pack_stats_t stats;
    unsigned long round, i, cases;
    int mode;
    CHECK(db_open(NULL, &db) == DB_OK);
    /* Random operations, with the store reopened after syncs. */
    CHECK(ds_page_store_memory(&memory, DB_PACK_BLOCK, &db->context) == DS_OK);
    borrow(&memory, &view);
    CHECK(db_pack_detect(&view) == 0);
    CHECK(db_pack_open(db, &store, &view, 1, 0) == DB_OK);
    CHECK(db_pack_detect(&memory) == 1);
    memset(&now, 0, sizeof(now));
    for (round = 0; round < 40; round++) {
        for (i = 0; i < 200; i++) operate(&store, round * 1000 + i);
        agree(&store, &now);
        CHECK(ds_page_store_sync(&store) == DS_OK);
        synced = now;
        ds_page_store_close(&store);
        borrow(&memory, &view);
        CHECK(db_pack_open(db, &store, &view, 0, 0) == DB_OK);
        agree(&store, &synced);
    }
    CHECK(db_pack_stats(&store, &stats) && stats.pages == now.count && stats.raw > 0 && stats.stored > stats.raw);
    CHECK(stats.blocks < 2 + 3 * now.count);
    ds_page_store_close(&store);
    ds_page_store_close(&memory);
    lazy_reader(db);
    /* Crashes: the store reopens as of its last sync. */
    cases = 0;
    for (mode = DS_FAULT_CRASH_LOSE; mode <= DS_FAULT_CRASH_TORN; mode++) {
        for (round = 0; round < 60; round++) {
            CHECK(ds_page_store_memory(&memory, DB_PACK_BLOCK, &db->context) == DS_OK);
            CHECK(ds_page_store_fault(&fault, &memory, NULL, NULL, &db->context) == DS_OK);
            borrow(&fault, &view);
            CHECK(db_pack_open(db, &store, &view, 1, 0) == DB_OK);
            memset(&now, 0, sizeof(now));
            synced = now;
            for (i = 0; i < 50 + next(300); i++) operate(&store, round * 1000 + i);
            previous = synced;
            /* Half the time the crash comes in the middle of a sync. */
            if (round % 2) {
                fail_nth = 1 + (int)next(12);
                CHECK(ds_fault_store_set(&fault, failing, NULL) == DS_OK);
                if (ds_page_store_sync(&store) == DS_OK) synced = now;
                CHECK(ds_fault_store_set(&fault, NULL, NULL) == DS_OK);
            }
            ds_page_store_close(&store);
            CHECK(ds_fault_store_crash(&fault, (ds_fault_crash_t)mode, round * 7919UL) == DS_OK);
            borrow(&fault, &view);
            CHECK(db_pack_open(db, &store, &view, 0, 0) == DB_OK);
            /* The last sync's state, or (a crash during a sync that had
             * written its superblock) the state it was syncing. */
            if (round % 2 == 0) CHECK(same(&store, &synced));
            if (same(&store, &synced)) now = synced;
            else if (same(&store, &previous)) now = previous;
            else CHECK(same(&store, &now));
            for (i = 0; i < 40; i++) operate(&store, 999999 + i);
            agree(&store, &now);
            CHECK(ds_page_store_sync(&store) == DS_OK);
            ds_page_store_close(&store);
            ds_page_store_close(&fault);
            ds_page_store_close(&memory);
            cases++;
        }
    }
    CHECK(db_close(db) == DB_OK);
    printf("compressed pages: %lu reopenings, a reader of a long map and %lu crash cases passed\n", 40UL, cases);
    return 0;
}
