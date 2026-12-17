/* C ABI checks for active and unsupported paged catalog generations. */
#include "db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #test); \
    exit(EXIT_FAILURE); } } while (0)

static void query(db_t *db, long expected)
{
    db_stmt_t *s;
    const db_batch_t *b;
    CHECK(db_prepare(db, "SELECT k FROM t WHERE n+7=24 AND LOWER(label)='id17'", &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->row_count == 1 && b->columns[0].valid[0] && b->columns[0].integers[0] == expected);
    CHECK(db_next(s, &b) == DB_DONE);
    db_finalize(s);
}

int main(int argc, char **argv)
{
    db_config_t config;
    db_t *db;
    db_memory_stats_t memory;
    CHECK(argc == 4);
    CHECK(!strcmp(db_status_name(DB_UNSUPPORTED), "UNSUPPORTED"));
    CHECK(!strcmp(db_status_sqlstate(DB_UNSUPPORTED), "0A000"));
    db_config_init(&config);
    config.memory_limit = 512UL*1024UL;
    if (!strcmp(argv[1], "unsupported")) {
        CHECK(db_open_live_reader(&config, argv[2], &db) == DB_UNSUPPORTED && !db);
        CHECK(db_open_live(NULL, argv[2], &db) == DB_OK);
        query(db, atol(argv[3]));
    } else {
        if (!strcmp(argv[1], "snapshot"))
            CHECK(db_open_snapshot_reader(&config, argv[2], &db) == DB_OK);
        else {
            CHECK(!strcmp(argv[1], "live"));
            CHECK(db_open_live_reader(&config, argv[2], &db) == DB_OK);
        }
        query(db, atol(argv[3]));
        db_memory_stats(db, &memory);
        CHECK(memory.peak <= config.memory_limit);
    }
    CHECK(db_close(db) == DB_OK);
    return EXIT_SUCCESS;
}
