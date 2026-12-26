/* Fail a private undo append, read or checksum under an actual paged
 * transaction. Keep the payload in memory and use only two keys so no
 * tail or payload I/O is needed. The test owns its temporary store. */
#include "db.h"
#include <dsa/structures/pager.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "paged_undo_io.c:%d: %s\n", __LINE__, #test); \
    exit(EXIT_FAILURE); } } while (0)

static ds_page_store_t *archive;
static int writing, reads, corrupt;
/* A store may write or read through another (a sealed store, under
 * DSADB_TEST_KEY, through its file's): only the outermost call counts. */
static int depth;

ds_status_t __real_ds_page_store_write(ds_page_store_t *, unsigned long, const void *);
ds_status_t __wrap_ds_page_store_write(ds_page_store_t *, unsigned long, const void *);
ds_status_t __real_ds_page_store_read(ds_page_store_t *, unsigned long, void *);
ds_status_t __wrap_ds_page_store_read(ds_page_store_t *, unsigned long, void *);

ds_status_t __wrap_ds_page_store_write(ds_page_store_t *store, unsigned long page, const void *buf)
{
    ds_status_t rc;
    if (writing && !depth) {
        if (!archive) archive = store;
        CHECK(archive == store);
        if (writing > 0 && !--writing) return DS_ERR_IO;
    }
    depth++;
    rc = __real_ds_page_store_write(store, page, buf);
    depth--;
    return rc;
}

ds_status_t __wrap_ds_page_store_read(ds_page_store_t *store, unsigned long page, void *buf)
{
    ds_status_t rc;
    int outer;
    outer = !depth;
    depth++;
    rc = __real_ds_page_store_read(store, page, buf);
    depth--;
    if (outer && store == archive && reads > 0 && !--reads) {
        if (!corrupt) return DS_ERR_IO;
        ((unsigned char *)buf)[0] ^= 1;
    }
    return rc;
}

static db_status_t sql(db_t *db, const char *text)
{
    db_stmt_t *s;
    db_status_t status;
    status = db_prepare(db, text, &s);
    if (status == DB_OK) {
        status = db_execute(s);
        db_finalize(s);
    }
    return status;
}

static void value(db_t *db, long expected)
{
    db_stmt_t *s;
    const db_batch_t *b;
    CHECK(db_prepare(db, "SELECT v FROM a WHERE k=1", &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->row_count == 1 && b->columns[0].integers[0] == expected);
    db_finalize(s);
}

static db_status_t change(db_t *db, int i)
{
    return sql(db, i % 2 ? "UPDATE b SET v=v+1 WHERE k=1" : "UPDATE a SET v=v+1 WHERE k=1");
}

static void exercise(const char *path, int failure)
{
    db_config_t config;
    db_t *db;
    db_stmt_t *prepared;
    db_paged_spill_stats_t spill;
    db_status_t status;
    int i;
    db_config_init(&config);
    config.memory_limit = 2UL << 20;
    CHECK(db_open_paged_writer(&config, path, &db) == DB_OK);
    CHECK(db_set_paged_write_memory(db, (size_t)-1) == DB_OK);
    CHECK(sql(db, "BEGIN") == DB_OK);
    archive = NULL;
    writing = -1;
    for (i = 0; i < 600; i++) CHECK(change(db, i) == DB_OK);
    CHECK(db_paged_spill_stats(db, &spill) && spill.undo_pages > 2 && archive != NULL);
    CHECK(sql(db, "SAVEPOINT s") == DB_OK);
    if (failure == 0) {
        /* Fail after two pages of a new batch, leaving the old prefix
         * intact. The preceding statements are still usable. */
        writing = 3;
        for (; i < 1200; i++) {
            status = change(db, i);
            if (status != DB_OK) break;
        }
        CHECK(i < 1200 && status == DB_IO && !writing);
        value(db, (i + 1) / 2);
        CHECK(sql(db, "ROLLBACK TO s") == DB_OK);
        value(db, 300);
        for (i = 0; i < 600; i++) CHECK(change(db, i) == DB_OK);
        CHECK(sql(db, "ROLLBACK") == DB_OK);
        value(db, 0);
    } else {
        writing = 0;
        CHECK(db_prepare(db, "SELECT v FROM a WHERE k=1", &prepared) == DB_OK);
        reads = 2;
        corrupt = failure == 2;
        status = corrupt ? DB_CORRUPT : DB_IO;
        CHECK(sql(db, "ROLLBACK") == status && !reads);
        CHECK(db_execute(prepared) == status);
        db_finalize(prepared);
        CHECK(sql(db, "COMMIT") == status);
    }
    archive = NULL;
    CHECK(db_close(db) == DB_OK);
    CHECK(db_open_live(NULL, path, &db) == DB_OK);
    value(db, 0);
    CHECK(db_close(db) == DB_OK);
}

int main(int argc, char **argv)
{
    db_t *db;
    int i;
    CHECK(argc == 2);
    CHECK(db_open_live(NULL, argv[1], &db) == DB_OK);
    CHECK(sql(db, "CREATE TABLE a(k INT PRIMARY KEY,v INT)") == DB_OK);
    CHECK(sql(db, "CREATE TABLE b(k INT PRIMARY KEY,v INT)") == DB_OK);
    CHECK(sql(db, "INSERT INTO a VALUES(1,0)") == DB_OK);
    CHECK(sql(db, "INSERT INTO b VALUES(1,0)") == DB_OK);
    CHECK(db_vacuum_indexed(db) == DB_OK && db_close(db) == DB_OK);
    for (i = 0; i < 3; i++) exercise(argv[1], i);
    puts("Private undo append failure, read failure and corrupt page passed");
    return 0;
}
