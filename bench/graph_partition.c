/* Native half of bench/db_graph_partition.py. Only use generated fixtures. */
#define _POSIX_C_SOURCE 200809L
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void check(db_t *db, db_status_t status)
{
    if (status == DB_OK) return;
    fprintf(stderr, "%s: %s\n", db_status_name(status),
            db ? db_last_error(db)->message : "could not open benchmark fixture");
    exit(EXIT_FAILURE);
}

static double milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) exit(EXIT_FAILURE);
    return (double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1000000.0;
}

static unsigned long count(const char *text, unsigned long max)
{
    unsigned long n;
    char *end;
    n = strtoul(text, &end, 10);
    if (*text == '-' || !n || *end || n > max) exit(EXIT_FAILURE);
    return n;
}

int main(int argc, char **argv)
{
    db_t *db;
    db_config_t config;
    db_stmt_t *s;
    db_graph_connectivity_t mode;
    db_graph_partition_t r;
    db_memory_stats_t memory;
    unsigned long i, repeat;
    size_t v;
    double start, elapsed;
    db_status_t status;
    const char *sql = "SELECT 0 AS kind,id,CAST(NULL AS INTEGER) AS src,"
                      "CAST(NULL AS INTEGER) AS dst FROM graph_vertex "
                      "UNION ALL SELECT 1,id,src,dst FROM graph_edge";
    if (argc != 5 || (strcmp(argv[2], "weak") && strcmp(argv[2], "strong"))) {
        fprintf(stderr, "usage: %s SNAPSHOT weak|strong REPEAT MEMORY_MIB\n", argv[0]);
        return EXIT_FAILURE;
    }
    mode = !strcmp(argv[2], "weak") ? DB_GRAPH_WEAK : DB_GRAPH_STRONG;
    repeat = count(argv[3], 10000UL);
    db_config_init(&config);
    config.memory_limit = count(argv[4], 4095UL) * 1024UL * 1024UL;
    status = db_open_snapshot_reader(&config, argv[1], &db);
    check(NULL, status);
    check(db, db_prepare(db, sql, &s));
    /* One warm-up. Send every result to the driver outside the timed interval. */
    for (i = 0; i <= repeat; i++) {
        start = milliseconds();
        status = db_graph_partition_run(s, mode, &r);
        elapsed = milliseconds() - start;
        check(db, status);
        db_memory_stats(db, &memory);
        printf("%.9f %lu %lu\n", elapsed, (unsigned long)memory.peak, (unsigned long)r.groups);
        for (v = 0; v < r.count; v++) printf("%ld %ld\n", r.rows[v].vertex, r.rows[v].label);
        puts("end");
        db_graph_partition_free(db, &r);
    }
    db_finalize(s);
    check(NULL, db_close(db));
    return ferror(stdout) ? EXIT_FAILURE : EXIT_SUCCESS;
}
