/* One indexed schema and one prepared statement, alternating hybrid_search.
 * CPU time includes the result fetch and checks. Load, index construction,
 * switch changes and two warm-ups are excluded. */
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static unsigned char near_point[ROWS+1];
static int result_rows;
static size_t matches, hits;

static void expected(int ceiling, int edge)
{
    long id;
    int distance;
    result_rows = 0;
    matches = hits = 0;
    memset(counts,0,sizeof(counts));
    memset(sums,0,sizeof(sums));
    for (distance=0; distance<17; ++distance)
        for (id=1; id<=ROWS; ++id) {
            if (id%17!=distance || (near_point[id] ? 4 : 40)>edge) continue;
            ++hits;
            if (id%1000>ceiling || id%5!=1) continue;
            ++matches;
            ++counts[id%3];
            sums[id%3] += id%1000;
            if (result_rows<K) ids[result_rows++] = id;
        }
}

/* Measure live bytes requested from the allocator, including DSADB's
 * allocation headers. The default benchmark keeps its usual allocator. */
typedef union prefix {
    size_t bytes;
    long double alignment;
    void *pointer;
} prefix_t;

typedef struct sample {
    size_t used, peak;
    int ceiling, edge, writes;
    char capacity[24];
    double write_us;
} sample_t;

static void *allocate(size_t bytes, void *user)
{
    sample_t *m = (sample_t *)user;
    prefix_t *p;
    if (bytes>(size_t)-1-sizeof(*p)) return NULL;
    p = (prefix_t *)malloc(sizeof(*p)+bytes);
    if (!p) return NULL;
    p->bytes = bytes;
    m->used += bytes;
    if (m->used>m->peak) m->peak = m->used;
    return p+1;
}

static void release(void *pointer, void *user)
{
    sample_t *m = (sample_t *)user;
    prefix_t *p;
    if (!pointer) return;
    p = (prefix_t *)pointer-1;
    m->used -= p->bytes;
    free(p);
}

static double elapsed(clock_t start, clock_t finish)
{
    if (start==(clock_t)-1 || finish==(clock_t)-1 || finish<start) exit(EXIT_FAILURE);
    return (double)(finish-start)*1000000.0/CLOCKS_PER_SEC;
}

static void measure(db_t *db, db_stmt_t *s, int pair, int enabled, sample_t *m)
{
    db_search_stats_t stats;
    const db_batch_t *batch;
    db_status_t status;
    size_t i, j, initial = 0, probe = 0;
    int pos = 0;
    long id;
    clock_t start, finish, probed = 0;
    if (m) {
        check(db,db_bind_integer(s,1,m->ceiling),"price");
        check(db,db_bind_integer(s,2,m->edge),"x");
        check(db,db_bind_integer(s,3,m->edge),"y");
        m->peak = initial = m->used;
    } else exec_sql(db,enabled ? "SET hybrid_search=on" : "SET hybrid_search=off");
    start = clock();
    check(db,db_execute(s),"query");
    if (m) {
        probed = clock();
        probe = m->peak - initial;
    }
    while ((status=db_next(s,&batch))==DB_ROW) {
        if (batch->column_count!=3) exit(EXIT_FAILURE);
        for (i=0; i<batch->row_count; ++i) {
            for (j=0; j<3; ++j)
                if (batch->columns[j].type!=DB_INTEGER || !batch->columns[j].valid[i]) exit(EXIT_FAILURE);
            if (pos>=result_rows) exit(EXIT_FAILURE);
            id = ids[pos++];
            if (batch->columns[0].integers[i]!=id || batch->columns[1].integers[i]!=counts[id%3] ||
                batch->columns[2].integers[i]!=sums[id%3]) {
                fprintf(stderr,"Mismatch in pair %d, hybrid_search=%d, row %d\n",pair,enabled,pos);
                exit(EXIT_FAILURE);
            }
        }
    }
    finish = clock();
    if (status!=DB_DONE) check(db,status,"fetch");
    if (pos!=result_rows) exit(EXIT_FAILURE);
    db_search_stats(s,&stats);
    if (m) {
        if (!stats.spatial_used || stats.spatial_candidates!=hits ||
            (stats.range_used && stats.text_used && stats.candidates!=matches)) {
            fprintf(stderr,"Unexpected counts for price %d, envelope %d, writes %d\n",
                    m->ceiling,m->edge,m->writes);
            exit(EXIT_FAILURE);
        }
        if (pair)
            printf("%d\t%s\t%d\t%d\t%d\t%d\t%d\t%lu\t%lu\t%lu\t%lu\t%lu\t%lu\t%lu\t%lu\t%.1f\t%.1f\t%.1f\n",
                   pair,m->capacity,m->ceiling,m->edge,m->writes,stats.range_used,stats.text_used,
                   (unsigned long)stats.spatial_candidates,(unsigned long)stats.candidates,
                   (unsigned long)matches,(unsigned long)stats.spatial_delta,(unsigned long)stats.spatial_builds,
                   (unsigned long)initial,(unsigned long)probe,(unsigned long)(m->peak-initial),
                   m->write_us,elapsed(start,probed),elapsed(start,finish));
    } else if (pair)
        printf("%d\t%d\t%d\t%d\t%d\t%lu\t%.1f\n",pair,enabled,stats.range_used,stats.text_used,
               stats.spatial_used,(unsigned long)stats.candidates,
               elapsed(start,finish));
    db_reset(s);
}

static void matrix(db_t *db, db_stmt_t *s, sample_t *m)
{
    static const int prices[] = {39,249,800};
    static const int edges[] = {1,10,50};
    static const int changes[] = {1,32,64,65,512,513};
    size_t i, j;
    int pair, id;
    char update[180];
    clock_t start;
    exec_sql(db,"SET hybrid_search=on");
    puts("pair\tcapacity\tprice\tedge\twrites\trange\ttext\tspatial_hits\tcandidates\tmatches\tdelta\tbuilds"
         "\tstart_bytes\tprobe_peak_extra_bytes\tquery_peak_extra_bytes\twrite_us\tprobe_us\tcpu_us");
    for (i=0; i<sizeof(prices)/sizeof(prices[0]); ++i)
        for (j=0; j<sizeof(edges)/sizeof(edges[0]); ++j) {
            m->ceiling = prices[i];
            m->edge = edges[j];
            expected(m->ceiling,m->edge);
            for (pair=0; pair<=PAIRS; ++pair) measure(db,s,pair,1,m);
        }
    /* Time the first read after each batch, including lazy refresh.
     * Flip every point in a prefix so the 64th/65th slots are distinct. */
    m->ceiling = 249;
    m->edge = 10;
    for (pair=1; pair<=PAIRS; ++pair)
        for (i=0; i<sizeof(changes)/sizeof(changes[0]); ++i) {
            m->writes = changes[i];
            sprintf(update,"UPDATE items SET site=CASE WHEN site='POINT(4 4)' "
                           "THEN 'POINT(40 40)' ELSE 'POINT(4 4)' END WHERE id<=%d",m->writes);
            start = clock();
            exec_sql(db,update);
            m->write_us = elapsed(start,clock());
            for (id=1; id<=m->writes; ++id) near_point[id] = !near_point[id];
            expected(m->ceiling,m->edge);
            measure(db,s,pair,1,m);
        }
}

int main(int argc, char **argv)
{
    db_config_t config;
    db_t *db;
    db_stmt_t *s;
    char load[400];
    int pair, id, detailed;
    sample_t sample;
    const char *query;
    static const char original[] =
        "SELECT id, CAST(COUNT(*) OVER (PARTITION BY region) AS INTEGER), "
        "CAST(SUM(price) OVER (PARTITION BY region) AS INTEGER) FROM items "
        "WHERE price<=249 AND to_tsvector('simple',body) @@ to_tsquery('simple','bike') "
        "AND ST_Intersects(site,ST_MakeEnvelope(0,0,10,10)) ORDER BY v <-> '[0,0]', id LIMIT 20";
    static const char bound[] =
        "SELECT id, CAST(COUNT(*) OVER (PARTITION BY region) AS INTEGER), "
        "CAST(SUM(price) OVER (PARTITION BY region) AS INTEGER) FROM items "
        "WHERE price<=? AND to_tsvector('simple',body) @@ to_tsquery('simple','bike') "
        "AND ST_Intersects(site,ST_MakeEnvelope(0,0,?,?)) ORDER BY v <-> '[0,0]', id LIMIT 20";
    detailed = (argc==2 || argc==3) && !strcmp(argv[1],"--matrix");
    if (argc!=1 && !detailed) {
        fprintf(stderr,"usage: %s [--matrix [spatial_delta_limit]]\n",argv[0]);
        return EXIT_FAILURE;
    }
    query = detailed ? bound : original;
    db_config_init(&config);
    memset(&sample,0,sizeof(sample));
    if (detailed) {
        config.allocate = allocate;
        config.release = release;
        config.allocator_user = &sample;
    }
    config.memory_limit = 256UL*1024UL*1024UL;
    if (db_open(&config,&db)!=DB_OK) return EXIT_FAILURE;
    if (argc==3) {
        check(db,db_set_setting(db,"spatial_delta_limit",argv[2]),"spatial_delta_limit");
        check(db,db_get_setting(db,"spatial_delta_limit",sample.capacity,sizeof(sample.capacity)),"limit");
    } else strcpy(sample.capacity,"default");
    for (id=1; id<=ROWS; ++id) near_point[id] = id%7==3;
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
    if (detailed) matrix(db,s,&sample);
    else {
        expected(249,10);
        if (result_rows!=K) exit(EXIT_FAILURE);
        puts("pair\thybrid\trange\ttext\tspatial\tcandidates\tcpu_us");
        for (pair=0; pair<=PAIRS; ++pair) {
            measure(db,s,pair,pair%2,NULL);
            measure(db,s,pair,1-pair%2,NULL);
        }
    }
    db_finalize(s);
    return db_close(db)==DB_OK && !sample.used ? EXIT_SUCCESS : EXIT_FAILURE;
}
