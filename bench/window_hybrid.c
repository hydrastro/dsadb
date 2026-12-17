/* One indexed schema and one prepared statement, alternating hybrid_search.
 * CPU time includes the result fetch and checks. Load, index construction,
 * switch changes and two warm-ups are excluded. */
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define ROWS 30000
#define K 20
#define PAIRS 7

static void check(db_t *db, db_status_t status, const char *sql)
{
    if (status != DB_OK) {
        fprintf(stderr,"%s: %s (%s)\n",sql,db_status_name(status),db_last_error(db)->message);
        exit(EXIT_FAILURE);
    }
}

static void exec_sql(db_t *db, const char *sql)
{
    db_stmt_t *s;
    check(db,db_prepare(db,sql,&s),sql);
    check(db,db_execute(s),sql);
    db_finalize(s);
}

/* Independent expected order by distance, then ascending ID. */
static long ids[K], counts[3], sums[3];

static void expected(void)
{
    long id;
    int distance, found = 0;
    for (distance=0; distance<17; ++distance)
        for (id=1; id<=ROWS; ++id) {
            if (id%17!=distance || id%1000>249 || id%5!=1 || id%7!=3) continue;
            ++counts[id%3];
            sums[id%3] += id%1000;
            if (found<K) ids[found++] = id;
        }
    if (found!=K) exit(EXIT_FAILURE);
}

static void measure(db_t *db, db_stmt_t *s, int pair, int enabled)
{
    db_search_stats_t stats;
    const db_batch_t *batch;
    db_status_t status;
    size_t i, j;
    int pos = 0;
    long id;
    clock_t start, finish;
    exec_sql(db,enabled ? "SET hybrid_search=on" : "SET hybrid_search=off");
    start = clock();
    check(db,db_execute(s),"query");
    while ((status=db_next(s,&batch))==DB_ROW) {
        if (batch->column_count!=3) exit(EXIT_FAILURE);
        for (i=0; i<batch->row_count; ++i) {
            for (j=0; j<3; ++j)
                if (batch->columns[j].type!=DB_INTEGER || !batch->columns[j].valid[i]) exit(EXIT_FAILURE);
            if (pos>=K) exit(EXIT_FAILURE);
            id = ids[pos++];
            if (batch->columns[0].integers[i]!=id || batch->columns[1].integers[i]!=counts[id%3] ||
                batch->columns[2].integers[i]!=sums[id%3]) {
                fprintf(stderr,"Mismatch in pair %d, hybrid_search=%d, row %d\n",pair,enabled,pos);
                exit(EXIT_FAILURE);
            }
        }
    }
    finish = clock();
    if (status!=DB_DONE || pos!=K || start==(clock_t)-1 || finish==(clock_t)-1 || finish<start)
        exit(EXIT_FAILURE);
    db_search_stats(s,&stats);
    if (pair)
        printf("%d\t%d\t%d\t%d\t%d\t%lu\t%.1f\n",pair,enabled,stats.range_used,stats.text_used,
               stats.spatial_used,(unsigned long)stats.candidates,
               (double)(finish-start)*1000000.0/CLOCKS_PER_SEC);
    db_reset(s);
}

int main(void)
{
    db_config_t config;
    db_t *db;
    db_stmt_t *s;
    char load[400];
    int pair;
    static const char query[] =
        "SELECT id, CAST(COUNT(*) OVER (PARTITION BY region) AS INTEGER), "
        "CAST(SUM(price) OVER (PARTITION BY region) AS INTEGER) FROM items "
        "WHERE price<=249 AND to_tsvector('simple',body) @@ to_tsquery('simple','bike') "
        "AND ST_Intersects(site,ST_MakeEnvelope(0,0,10,10)) ORDER BY v <-> '[0,0]', id LIMIT 20";
    db_config_init(&config);
    config.memory_limit = 256UL*1024UL*1024UL;
    if (db_open(&config,&db)!=DB_OK) return EXIT_FAILURE;
    expected();
    exec_sql(db,"CREATE TABLE items(id INTEGER PRIMARY KEY, region INTEGER, price INTEGER, "
                "body TEXT, site TEXT, v VECTOR(2))");
    sprintf(load,"INSERT INTO items SELECT n, n%%3, n%%1000, "
                 "CASE WHEN n%%5=1 THEN 'bike' ELSE 'car' END, "
                 "CASE WHEN n%%7=3 THEN 'POINT(4 4)' ELSE 'POINT(40 40)' END, "
                 "'[' || CAST(n%%17 AS TEXT) || ',0]' FROM generate_series(1,%d) AS t(n)",ROWS);
    exec_sql(db,load);
    exec_sql(db,"CREATE INDEX price_ix ON items(price)");
    exec_sql(db,"CREATE INDEX words ON items USING gin(to_tsvector('simple',body))");
    exec_sql(db,"CREATE INDEX place ON items USING rtree(site)");
    check(db,db_prepare(db,query,&s),query);
    puts("pair\thybrid\trange\ttext\tspatial\tcandidates\tcpu_us");
    for (pair=0; pair<=PAIRS; ++pair) {
        measure(db,s,pair,pair%2);
        measure(db,s,pair,1-pair%2);
    }
    db_finalize(s);
    return db_close(db)==DB_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
