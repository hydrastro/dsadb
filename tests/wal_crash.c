/* Exercise the SQL change codec over DSA's volatile/durable storage model,
 * plain, through the encrypted page layer (cipher.c), where a crash tears
 * sealed pages, which must read as damaged ones do, and over compressed
 * pages (pack.c), whose map and superblocks a crash cuts anywhere. */
#include "snapshot.h"
#include "cipher.h"
#include "pack.h"
#include <dsa/structures/fault_store.h>
#include <dsa/structures/wal_store.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "wal_crash.c:%d: %s\n", __LINE__, #x); \
    exit(EXIT_FAILURE); } } while (0)

static ds_status_t fail_sync(ds_fault_op_t op, unsigned long page, unsigned long nth, void *u)
{
    (void)page; (void)nth; (void)u;
    return op == DS_FAULT_SYNC ? DS_ERR_IO : DS_OK;
}

static void sql(db_t *db, const char *text)
{
    db_stmt_t *s;
    CHECK(db_prepare(db, text, &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
}

static int verify(ds_page_store_t *wal)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    int newer;
    CHECK(db_open(NULL, &db) == DB_OK && db_delta_replay(db, wal) == DB_OK);
    CHECK(db_prepare(db, "SELECT id,n,ROW_ID() FROM t", &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 2);
    newer = b->columns[0].integers[1] == 3;
    CHECK(b->columns[0].integers[0] == 1 && b->columns[0].integers[1] == (newer ? 3 : 2));
    CHECK(b->columns[1].integers[0] == (newer ? 11 : 10));
    CHECK(b->columns[1].integers[1] == (newer ? 30 : 20));
    CHECK(!strcmp(b->columns[2].texts[0].data, "1"));
    CHECK(!strcmp(b->columns[2].texts[1].data, newer ? "3" : "2"));
    CHECK(db_next(s, &b) == DB_DONE); db_finalize(s);
    CHECK(db_prepare(db, newer ? "SELECT v,ROW_ID() FROM lifecycle" :
                                  "SELECT n,ROW_ID() FROM old_name", &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 1);
    CHECK(b->columns[0].integers[0] == (newer ? 99 : 13));
    CHECK(!strcmp(b->columns[1].texts[0].data, newer ? "1" : "2"));
    db_finalize(s);
    CHECK(db_prepare(db, newer ? "TABLE old_name" : "TABLE lifecycle", &s) == DB_NOT_FOUND);
    if (newer) {
        CHECK(db_prepare(db, "SELECT v FROM u", &s) == DB_OK && db_execute(s) == DB_OK);
        CHECK(db_next(s, &b) == DB_ROW && b->row_count == 1 && b->columns[0].texts[0].size == 9000);
        CHECK(b->columns[0].texts[0].data[0] == 'A' && b->columns[0].texts[0].data[8999] == 'Z');
        db_finalize(s);
    } else CHECK(db_prepare(db, "SELECT v FROM u", &s) == DB_NOT_FOUND);
    sql(db, "INSERT INTO t VALUES(99,0)");
    CHECK(db_prepare(db, "SELECT ROW_ID() FROM t WHERE id=99", &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 1);
    CHECK(!strcmp(b->columns[0].texts[0].data, newer ? "5" : "3"));
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
    return newer;
}

/* A store passed through without being owned: the layer stacked on it
 * closes, the fault store underneath stays to be crashed. */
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

static int sealed, packed;
static db_keyring_t *keys;

/* The store the WAL sees over a fault store: itself, or sealed; the
 * data store's pages compressed when packed (made when create). */
static void over(db_t *db, ds_page_store_t *fault, unsigned member, ds_page_store_t *out, int create)
{
    ds_page_store_t borrowed, sealed_view;
    borrowed.ops = &borrow_ops;
    borrowed.impl = fault;
    borrowed.page_size = fault->page_size;
    if (sealed) {
        CHECK(db_cipher_store(db, &sealed_view, &borrowed, keys, member) == DB_OK);
        borrowed = sealed_view;
    }
    if (packed && member == DB_MEMBER_DATA) CHECK(db_pack_open(db, out, &borrowed, create, 0) == DB_OK);
    else *out = borrowed;
}

static void trial(int phase, ds_fault_crash_t mode, unsigned long seed)
{
    db_t *db;
    db_stmt_t *s;
    static char large[9000];
    ds_page_store_t home, log, volatile_home, volatile_log, wal, data_view, log_view;
    int newer;
    size_t page;
    CHECK(db_open(NULL, &db) == DB_OK);
    page = sealed ? DB_CIPHER_PAGE : DB_PAGE_BYTES;
    if (sealed) CHECK((keys = db_keyring_ephemeral(db)) != NULL);
    /* A compressed data file's blocks are four pages. */
    CHECK(ds_page_store_memory(&home, packed ? DB_PACK_BLOCK + (sealed ? DB_CIPHER_TRAILER : 0) : page,
                               &db->context) == DS_OK);
    CHECK(ds_page_store_memory(&log, page, &db->context) == DS_OK);
    CHECK(ds_page_store_fault(&volatile_home, &home, NULL, NULL, &db->context) == DS_OK);
    CHECK(ds_page_store_fault(&volatile_log, &log, NULL, NULL, &db->context) == DS_OK);
    over(db, &volatile_home, DB_MEMBER_DATA, &data_view, 1);
    over(db, &volatile_log, DB_MEMBER_LOG, &log_view, 1);
    CHECK(ds_page_store_wal(&wal, &data_view, &log_view, NULL, &db->context) == DS_OK);
    sql(db, "BEGIN"); sql(db, "CREATE TABLE t(id INT PRIMARY KEY,n INT)");
    sql(db, "INSERT INTO t VALUES (1,10),(2,20)");
    sql(db, "CREATE TABLE old_name(n INT PRIMARY KEY)");
    sql(db, "INSERT INTO old_name VALUES (1),(13)"); sql(db, "DELETE FROM old_name WHERE n=1");
    CHECK(db_delta_write(db, &wal, 0) == DB_OK && ds_page_store_sync(&wal) == DS_OK);
    sql(db, "COMMIT");
    sql(db, "BEGIN"); sql(db, "UPDATE t SET n=n+1 WHERE id=1"); sql(db, "DELETE FROM t WHERE id=2");
    sql(db, "INSERT INTO t VALUES (3,30),(4,40)"); sql(db, "DELETE FROM t WHERE id=4");
    sql(db, "ALTER TABLE old_name RENAME TO lifecycle"); sql(db, "ALTER TABLE lifecycle RENAME n TO v");
    sql(db, "TRUNCATE lifecycle RESTART IDENTITY"); sql(db, "INSERT INTO lifecycle VALUES(99)");
    sql(db, "CREATE TABLE old_name(x TEXT)"); sql(db, "DROP TABLE old_name");
    sql(db, "CREATE TABLE u(v TEXT)");
    large[0] = 'A'; large[8999] = 'Z';
    CHECK(db_prepare(db, "INSERT INTO u VALUES (?)", &s) == DB_OK);
    CHECK(db_bind_text(s, 1, large, sizeof(large)) == DB_OK && db_execute(s) == DB_OK); db_finalize(s);
    CHECK(db_delta_write(db, &wal, 0) == DB_OK);
    if (phase == 1) {
        CHECK(ds_fault_store_set(&volatile_log, fail_sync, NULL) == DS_OK);
        CHECK(ds_page_store_sync(&wal) == DS_ERR_IO);
    } else if (phase >= 2) {
        CHECK(ds_page_store_sync(&wal) == DS_OK);
        if (phase >= 5) {
            sql(db, "COMMIT");
            CHECK(ds_wal_store_checkpoint(&wal) == DS_OK);
            CHECK(db_delta_compact(db, &wal, NULL) == DB_OK);
            if (phase == 6) {
                CHECK(ds_fault_store_set(&volatile_log, fail_sync, NULL) == DS_OK);
                CHECK(ds_page_store_sync(&wal) == DS_ERR_IO);
            } else if (phase >= 7) {
                CHECK(ds_page_store_sync(&wal) == DS_OK);
                if (phase >= 8) {
                    CHECK(ds_fault_store_set(phase == 8 ? &volatile_home : &volatile_log,
                                             fail_sync, NULL) == DS_OK);
                    CHECK(ds_wal_store_checkpoint(&wal) == DS_ERR_IO);
                }
            }
        }
        if (phase == 3 || phase == 4) {
            CHECK(ds_fault_store_set(phase == 3 ? &volatile_home : &volatile_log, fail_sync, NULL) == DS_OK);
            CHECK(ds_wal_store_checkpoint(&wal) == DS_ERR_IO);
        }
    }
    ds_page_store_close(&wal);
    ds_page_store_close(&data_view); ds_page_store_close(&log_view);
    CHECK(ds_fault_store_set(&volatile_log, NULL, NULL) == DS_OK);
    CHECK(ds_fault_store_set(&volatile_home, NULL, NULL) == DS_OK);
    CHECK(ds_fault_store_crash(&volatile_home, mode, seed) == DS_OK);
    CHECK(ds_fault_store_crash(&volatile_log, mode, seed + 1) == DS_OK);
    over(db, &volatile_home, DB_MEMBER_DATA, &data_view, 0);
    over(db, &volatile_log, DB_MEMBER_LOG, &log_view, 0);
    CHECK(ds_page_store_wal(&wal, &data_view, &log_view, NULL, &db->context) == DS_OK);
    newer = verify(&wal);
    if (phase == 0 || (phase == 1 && mode == DS_FAULT_CRASH_LOSE)) CHECK(!newer);
    if (phase >= 2 || (phase == 1 && mode == DS_FAULT_CRASH_ALL)) CHECK(newer);
    ds_page_store_close(&wal);
    ds_page_store_close(&data_view); ds_page_store_close(&log_view);
    ds_page_store_close(&volatile_log); ds_page_store_close(&volatile_home);
    ds_page_store_close(&log); ds_page_store_close(&home);
    if (sealed) { db_keyring_free(db, keys); keys = NULL; }
    CHECK(db_close(db) == DB_OK);
}

int main(void)
{
    int phase, mode, n, cases;
    cases = 0;
    for (packed = 0; packed <= 1; packed++)
    for (sealed = 0; sealed <= 1; sealed++)
        for (phase = 0; phase <= 9; phase++) {
            for (mode = DS_FAULT_CRASH_LOSE; mode <= DS_FAULT_CRASH_TORN; mode++) {
                for (n = 0; n < (mode >= DS_FAULT_CRASH_SUBSET ? 32 : 1); n++) {
                    trial(phase, (ds_fault_crash_t)mode, (unsigned long)n * 3457UL);
                    cases++;
                }
            }
        }
    printf("DSA simulated storage crash cases passed: %d, plain, sealed, compressed and both\n", cases);
    return 0;
}
