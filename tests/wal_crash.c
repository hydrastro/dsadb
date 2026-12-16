/* Exercise the SQL change codec over DSA's volatile/durable storage model. */
#include "snapshot.h"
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

static void trial(int phase, ds_fault_crash_t mode, unsigned long seed)
{
    db_t *db;
    db_stmt_t *s;
    static char large[9000];
    ds_page_store_t home, log, volatile_home, volatile_log, wal;
    int newer;
    CHECK(db_open(NULL, &db) == DB_OK);
    CHECK(ds_page_store_memory(&home, DB_PAGE_BYTES, &db->context) == DS_OK);
    CHECK(ds_page_store_memory(&log, DB_PAGE_BYTES, &db->context) == DS_OK);
    CHECK(ds_page_store_fault(&volatile_home, &home, NULL, NULL, &db->context) == DS_OK);
    CHECK(ds_page_store_fault(&volatile_log, &log, NULL, NULL, &db->context) == DS_OK);
    CHECK(ds_page_store_wal(&wal, &volatile_home, &volatile_log, NULL, &db->context) == DS_OK);
    sql(db, "BEGIN"); sql(db, "CREATE TABLE t(id INT PRIMARY KEY,n INT)");
    sql(db, "INSERT INTO t VALUES (1,10),(2,20)");
    sql(db, "CREATE TABLE old_name(n INT PRIMARY KEY)");
    sql(db, "INSERT INTO old_name VALUES (1),(13)"); sql(db, "DELETE FROM old_name WHERE n=1");
    CHECK(db_delta_write(db, &wal) == DB_OK && ds_page_store_sync(&wal) == DS_OK);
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
    CHECK(db_delta_write(db, &wal) == DB_OK);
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
    CHECK(ds_fault_store_set(&volatile_log, NULL, NULL) == DS_OK);
    CHECK(ds_fault_store_set(&volatile_home, NULL, NULL) == DS_OK);
    CHECK(ds_fault_store_crash(&volatile_home, mode, seed) == DS_OK);
    CHECK(ds_fault_store_crash(&volatile_log, mode, seed + 1) == DS_OK);
    CHECK(ds_page_store_wal(&wal, &volatile_home, &volatile_log, NULL, &db->context) == DS_OK);
    newer = verify(&wal);
    if (phase == 0 || (phase == 1 && mode == DS_FAULT_CRASH_LOSE)) CHECK(!newer);
    if (phase >= 2 || (phase == 1 && mode == DS_FAULT_CRASH_ALL)) CHECK(newer);
    ds_page_store_close(&wal); ds_page_store_close(&volatile_log); ds_page_store_close(&volatile_home);
    ds_page_store_close(&log); ds_page_store_close(&home); CHECK(db_close(db) == DB_OK);
}

int main(void)
{
    int phase, mode, n, cases;
    cases = 0;
    for (phase = 0; phase <= 9; phase++) {
        for (mode = DS_FAULT_CRASH_LOSE; mode <= DS_FAULT_CRASH_TORN; mode++) {
            for (n = 0; n < (mode >= DS_FAULT_CRASH_SUBSET ? 32 : 1); n++) {
                trial(phase, (ds_fault_crash_t)mode, (unsigned long)n * 3457UL);
                cases++;
            }
        }
    }
    printf("DSA simulated storage crash cases passed: %d\n", cases);
    return 0;
}
