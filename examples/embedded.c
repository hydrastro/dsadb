#include "db.h"
#include <stdio.h>
#include <stdlib.h>

static int fail(db_t *db, db_stmt_t *stmt)
{
    const db_error_t *error;
    error = db_last_error(db);
    fprintf(stderr, "%s: %s\n", db_status_name(error->code), error->message);
    db_finalize(stmt);
    db_close(db);
    return EXIT_FAILURE;
}

int main(void)
{
    db_t *db;
    db_stmt_t *stmt;
    db_status_t status;
    db_config_t config;
    const db_batch_t *batch;
    size_t i;
    db_config_init(&config);
    config.memory_limit = 1024UL * 1024UL;
    config.batch_rows = 64;
    if (db_open(&config, &db) != DB_OK) return EXIT_FAILURE;
    if (db_prepare(db, "CREATE TABLE accounts(id INTEGER PRIMARY KEY, balance INTEGER)", &stmt) != DB_OK)
        return fail(db, stmt);
    if (db_execute(stmt) != DB_OK) return fail(db, stmt);
    db_finalize(stmt);
    if (db_prepare(db, "INSERT INTO accounts VALUES (?, ?)", &stmt) != DB_OK)
        return fail(db, stmt);
    if (db_bind_integer(stmt, 1, 7) != DB_OK ||
        db_bind_integer(stmt, 2, 120) != DB_OK || db_execute(stmt) != DB_OK)
        return fail(db, stmt);
    db_finalize(stmt);
    if (db_prepare(db, "SELECT balance FROM accounts WHERE id = ?", &stmt) != DB_OK)
        return fail(db, stmt);
    if (db_bind_integer(stmt, 1, 7) != DB_OK || db_execute(stmt) != DB_OK)
        return fail(db, stmt);
    while ((status = db_next(stmt, &batch)) == DB_ROW) {
        for (i = 0; i < batch->row_count; i++) {
            if (batch->columns[0].valid[i])
                printf("balance: %ld\n", batch->columns[0].integers[i]);
        }
    }
    if (status != DB_DONE) return fail(db, stmt);
    db_finalize(stmt);
    return db_close(db) == DB_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
