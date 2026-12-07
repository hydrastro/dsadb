/* CPU-time microbenchmark. Same prepared query semantics, index vs full scan.
 * This is not a workload suite or a comparison with another database. */
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static void require(db_t *db, db_status_t actual, db_status_t expected)
{
    if (actual != expected) {
        fprintf(stderr, "%s: %s\n", db_status_name(actual), db_last_error(db)->message);
        exit(EXIT_FAILURE);
    }
}

static unsigned long parse_count(const char *text, unsigned long maximum)
{
    char *end;
    unsigned long count;
    count = strtoul(text, &end, 10);
    if (*text == '\0' || *end != '\0' || count == 0 || count > maximum) {
        fputs("counts must be positive and within benchmark limits\n", stderr);
        exit(EXIT_FAILURE);
    }
    return count;
}

static double lookups(db_t *db, const char *sql, unsigned long rows,
                      unsigned long queries, unsigned long *checksum)
{
    db_stmt_t *stmt;
    const db_batch_t *batch;
    unsigned long i;
    unsigned long key;
    unsigned long sum;
    clock_t start;
    clock_t end;
    require(db, db_prepare(db, sql, &stmt), DB_OK);
    printf("plan: %s\n", db_explain(stmt));
    sum = 0;
    start = clock();
    for (i = 0; i < queries; i++) {
        key = (i * 7919UL) % rows;
        require(db, db_bind_integer(stmt, 1, (long)key), DB_OK);
        require(db, db_execute(stmt), DB_OK);
        require(db, db_next(stmt, &batch), DB_ROW);
        if (batch->row_count != 1 || !batch->columns[0].valid[0] ||
            batch->columns[0].integers[0] != (long)key * 2) {
            fputs("incorrect benchmark result\n", stderr); exit(EXIT_FAILURE);
        }
        sum += (unsigned long)batch->columns[0].integers[0];
        require(db, db_next(stmt, &batch), DB_DONE);
    }
    end = clock();
    db_finalize(stmt);
    if (start == (clock_t)-1 || end == (clock_t)-1 || end < start) {
        fputs("CPU clock unavailable or wrapped\n", stderr); exit(EXIT_FAILURE);
    }
    *checksum = sum;
    return (double)(end - start) / (double)CLOCKS_PER_SEC;
}

int main(int argc, char **argv)
{
    db_t *db;
    db_stmt_t *stmt;
    db_config_t config;
    db_memory_stats_t memory;
    unsigned long rows;
    unsigned long queries;
    unsigned long i;
    unsigned long index_sum;
    unsigned long scan_sum;
    double indexed;
    double scanned;
    rows = 10000; queries = 1000;
    if (argc > 3) { fputs("usage: bench [rows<=100000] [lookups<=100000]\n", stderr); return EXIT_FAILURE; }
    if (argc > 1) rows = parse_count(argv[1], 100000UL);
    if (argc > 2) queries = parse_count(argv[2], 100000UL);
    db_config_init(&config);
    config.memory_limit = 128UL * 1024UL * 1024UL;
    config.batch_rows = 1;
    if (db_open(&config, &db) != DB_OK) return EXIT_FAILURE;
    require(db, db_prepare(db, "CREATE TABLE items(id INTEGER PRIMARY KEY, value INTEGER)", &stmt), DB_OK);
    require(db, db_execute(stmt), DB_OK); db_finalize(stmt);
    require(db, db_prepare(db, "INSERT INTO items VALUES (?, ?)", &stmt), DB_OK);
    for (i = 0; i < rows; i++) {
        require(db, db_bind_integer(stmt, 1, (long)i), DB_OK);
        require(db, db_bind_integer(stmt, 2, (long)i * 2), DB_OK);
        require(db, db_execute(stmt), DB_OK);
    }
    db_finalize(stmt);
    printf("rows=%lu queries=%lu batch_rows=1; CPU seconds; no persistence\n", rows, queries);
    indexed = lookups(db, "SELECT value FROM items WHERE id = ?", rows, queries, &index_sum);
    scanned = lookups(db, "SELECT value FROM items WHERE id + 0 = ?", rows, queries, &scan_sum);
    if (index_sum != scan_sum) return EXIT_FAILURE;
    printf("indexed_seconds=%.6f scan_seconds=%.6f checksum=%lu\n", indexed, scanned, index_sum);
    db_memory_stats(db, &memory);
    printf("memory_used=%lu memory_peak=%lu\n", (unsigned long)memory.used, (unsigned long)memory.peak);
    return db_close(db) == DB_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
