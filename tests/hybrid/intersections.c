/* Interrupt or fail each operation of a warmed probe. Even a failed
 * optional index must leave the statement reusable and every total exact. */
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROWS 1024

typedef struct tracker {
    size_t live, calls, reject, steps, stop, ceiling, blocked;
} tracker_t;

static void *allocate(size_t bytes, void *user)
{
    tracker_t *m = (tracker_t *)user;
    void *p;
    if (++m->calls == m->reject) return NULL;
    if (m->ceiling && bytes>m->ceiling) {
        ++m->blocked;
        return NULL;
    }
    p = malloc(bytes);
    if (p) ++m->live;
    return p;
}

static void release(void *p, void *user)
{
    tracker_t *m = (tracker_t *)user;
    if (p) --m->live;
    free(p);
}

static int progress(void *user)
{
    tracker_t *m = (tracker_t *)user;
    return ++m->steps == m->stop;
}

static void check(db_t *db, db_status_t status, const char *what)
{
    if (status != DB_OK) {
        fprintf(stderr,"%s: %s (%s)\n",what,db_status_name(status),db_last_error(db)->message);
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

static long ids[3], counts[3], sums[3];
static size_t matches, points;

static void expected(void)
{
    long id;
    int d;
    for (d=0; d<17; ++d)
        for (id=1; id<=ROWS; ++id) {
            if (id%17!=d || id%7!=3) continue;
            ++points;
            if (id%101>24 || id%5!=1) continue;
            ++counts[id%3];
            sums[id%3] += id%101;
            if (matches<3) ids[matches] = id;
            ++matches;
        }
    if (matches<=3) exit(EXIT_FAILURE);
}

enum { ANY_ACCESS, INTERSECTION, POINTS_ONLY };

static db_search_stats_t fetch(db_t *db, db_stmt_t *s, int access)
{
    const db_batch_t *b;
    db_search_stats_t stats;
    db_status_t st;
    size_t i, j, pos = 1;
    long id;
    while ((st=db_next(s,&b))==DB_ROW) {
        if (b->column_count!=3) exit(EXIT_FAILURE);
        for (i=0; i<b->row_count; ++i) {
            for (j=0; j<3; ++j)
                if (b->columns[j].type!=DB_INTEGER || !b->columns[j].valid[i]) exit(EXIT_FAILURE);
            if (pos>=3) exit(EXIT_FAILURE);
            id = ids[pos++];
            if (b->columns[0].integers[i]!=id || b->columns[1].integers[i]!=counts[id%3] ||
                b->columns[2].integers[i]!=sums[id%3]) {
                fprintf(stderr,"Incorrect order or incomplete partition at position %lu\n",(unsigned long)pos);
                exit(EXIT_FAILURE);
            }
        }
    }
    if (st!=DB_DONE) check(db,st,"fetch");
    if (pos!=3) exit(EXIT_FAILURE);
    db_search_stats(s,&stats);
    if (access!=ANY_ACCESS && (!stats.spatial_used || stats.candidates!=matches ||
        stats.spatial_candidates!=points || stats.range_used!=(access==INTERSECTION) ||
        stats.text_used!=(access==INTERSECTION))) {
        fprintf(stderr,"Incomplete probe: %d %d %d, %lu matches and %lu points\n",
                stats.range_used,stats.text_used,stats.spatial_used,
                (unsigned long)stats.candidates,(unsigned long)stats.spatial_candidates);
        exit(EXIT_FAILURE);
    }
    db_reset(s);
    return stats;
}

static void retry(db_t *db, db_stmt_t *s, int access)
{
    db_reset(s);
    check(db,db_execute(s),"retry");
    fetch(db,s,access);
}

static void exercise(db_t *db, db_stmt_t *s, tracker_t *m, int access)
{
    size_t calls, steps, i, fallbacks = 0;
    db_status_t st;
    check(db,db_execute(s),"warm up");
    fetch(db,s,INTERSECTION);
    m->calls = m->steps = m->stop = 0;
    db_set_progress_handler(db,1,progress,m);
    check(db,db_execute(s),"measure");
    db_set_progress_handler(db,0,NULL,NULL);
    steps = m->steps;
    calls = m->calls;
    fetch(db,s,access);
    if (!calls || steps<points) exit(EXIT_FAILURE);
    for (i=1; i<=steps; ++i) {
        m->steps = 0;
        m->stop = i;
        db_set_progress_handler(db,1,progress,m);
        st = db_execute(s);
        db_set_progress_handler(db,0,NULL,NULL);
        if (st!=DB_CANCELLED || strcmp(db_last_error(db)->sqlstate,"57014")!=0) {
            fprintf(stderr,"Cancellation %lu/%lu: %s (%s)\n",(unsigned long)i,(unsigned long)steps,
                    db_status_name(st),db_last_error(db)->sqlstate);
            exit(EXIT_FAILURE);
        }
        retry(db,s,access);
    }
    for (i=1; i<=calls; ++i) {
        m->calls = 0;
        m->reject = i;
        st = db_execute(s);
        m->reject = 0;
        if (m->calls<i) exit(EXIT_FAILURE);
        if (st==DB_OK) {
            ++fallbacks;
            fetch(db,s,ANY_ACCESS);
        } else if (st!=DB_NOMEM && st!=DB_LIMIT) check(db,st,"allocation failure");
        retry(db,s,access);
    }
    if (!fallbacks) exit(EXIT_FAILURE);
    printf("%s: %lu cancellations, %lu allocation failures (%lu exact fallbacks), retries matched\n",
           access==INTERSECTION ? "Hybrid intersections" : "Bounded point ranking",
           (unsigned long)steps,(unsigned long)calls,(unsigned long)fallbacks);
}

/* A reservation for 4096 changes exceeds 64 KiB on both ILP32 and
 * LP64. Reject large allocations only during the probe. A pending move
 * out of the box must survive a failed resize of an existing tree. */
static void reservation(db_t *db, db_stmt_t *s, tracker_t *m, int cold)
{
    db_search_stats_t stats;
    if (cold) {
        exec_sql(db,"SET spatial_delta_limit=0");
        retry(db,s,INTERSECTION);
    }
    exec_sql(db,cold ? "UPDATE items SET site='POINT(40 40)' WHERE id=10" :
                       "UPDATE items SET site='POINT(40 40)' WHERE id=3");
    --points;
    exec_sql(db,"SET spatial_delta_limit=4096");
    m->blocked = 0;
    m->ceiling = 65536UL;
    check(db,db_execute(s),"reservation fallback");
    m->ceiling = 0;
    stats = fetch(db,s,ANY_ACCESS);
    if (!m->blocked || stats.spatial_used || !stats.text_used || !stats.range_used)
        exit(EXIT_FAILURE);
    check(db,db_execute(s),"retry reservation");
    stats = fetch(db,s,INTERSECTION);
    if (stats.spatial_builds!=(size_t)cold || stats.spatial_delta!=(size_t)!cold)
        exit(EXIT_FAILURE);
}

/* Four changed slots fill the trial on this table. The fourth row
 * contributes to both windows before QUALIFY keeps the first three. */
static void ranked(db_t *db, tracker_t *m)
{
    static const char query[] =
        "SELECT id, CAST(COUNT(*) OVER () AS INTEGER), CAST(SUM(price) OVER () AS INTEGER) "
        "FROM items WHERE price<=24 AND to_tsvector('simple',body) @@ to_tsquery('simple','bike') "
        "AND ST_Within(site,ST_MakeEnvelope(0,0,3,3)) "
        "QUALIFY ROW_NUMBER() OVER (ORDER BY v <-> ?,id)<=3 ORDER BY id LIMIT 2 OFFSET 1";
    db_stmt_t *s;
    int i;
    exec_sql(db,"UPDATE items SET site='POINT(2 2)',body='bike',price=4 WHERE id<=4");
    matches = points = 4;
    for (i=0; i<3; ++i) {
        ids[i] = i+1;
        counts[i] = 4;
        sums[i] = 16;
    }
    check(db,db_prepare(db,query,&s),query);
    check(db,db_bind_text(s,1,"[0,0]",5),"rank vector");
    exercise(db,s,m,POINTS_ONLY);
    db_finalize(s);
}

/* A wire client can send all of these as untyped strings. A fractional
 * radius and the SRID position distinguish the numeric argument types. */
static void untyped(db_t *db, tracker_t *m)
{
    static const char query[] =
        "SELECT id, CAST(COUNT(*) OVER () AS INTEGER), CAST(SUM(price) OVER () AS INTEGER) "
        "FROM items WHERE price<=24 AND to_tsvector('simple',body) @@ to_tsquery('simple','bike & bike') "
        "AND ST_DWithin(site,ST_Point(?,?,?),?) "
        "QUALIFY ROW_NUMBER() OVER (ORDER BY v <-> '[0,0]',id) BETWEEN 1 AND 3 ORDER BY id LIMIT 2 OFFSET 1";
    db_stmt_t *s;
    check(db,db_prepare(db,query,&s),query);
    if (db_parameter_type(s,1)!=DB_DOUBLE || db_parameter_type(s,2)!=DB_DOUBLE ||
        db_parameter_type(s,3)!=DB_INTEGER || db_parameter_type(s,4)!=DB_DOUBLE) exit(EXIT_FAILURE);
    check(db,db_bind_untyped(s,1,"2.125",5),"x");
    check(db,db_bind_untyped(s,2,"2",1),"y");
    check(db,db_bind_untyped(s,3,"0",1),"SRID");
    check(db,db_bind_untyped(s,4,"0.125",5),"radius");
    exec_sql(db,"UPDATE items SET site='POINT(2.125 2)' WHERE id=2");
    exercise(db,s,m,POINTS_ONLY);
    db_finalize(s);
    check(db,db_prepare(db,"SELECT ST_Intersects(?,ST_MakeEnvelope(?,?,?,?,?))",&s),"envelope types");
    if (db_parameter_type(s,1)!=DB_TEXT || db_parameter_type(s,2)!=DB_DOUBLE ||
        db_parameter_type(s,5)!=DB_DOUBLE || db_parameter_type(s,6)!=DB_INTEGER) exit(EXIT_FAILURE);
    db_finalize(s);
    puts("Untyped spatial arguments: coordinates, SRID, geometry and radius matched");
}

int main(void)
{
    db_config_t config;
    tracker_t m;
    db_t *db;
    db_stmt_t *s;
    char sql[400];
    static const char query[] =
        "SELECT id, CAST(COUNT(*) OVER (PARTITION BY region) AS INTEGER), "
        "CAST(SUM(price) OVER (PARTITION BY region) AS INTEGER) FROM items "
        "WHERE price<=24 AND to_tsvector('simple',body) @@ to_tsquery('simple','bike') "
        "AND ST_Intersects(site,ST_MakeEnvelope(0,0,10,10)) ORDER BY v <-> '[0,0]', id LIMIT 2 OFFSET 1";
    memset(&m,0,sizeof(m));
    db_config_init(&config);
    config.memory_limit = 64UL*1024UL*1024UL;
    config.allocate = allocate;
    config.release = release;
    config.allocator_user = &m;
    if (db_open(&config,&db)!=DB_OK) return EXIT_FAILURE;
    expected();
    exec_sql(db,"SET hybrid_search=on");
    exec_sql(db,"CREATE TABLE items(id INTEGER PRIMARY KEY, region INTEGER, price INTEGER, "
                "body TEXT, site TEXT, v VECTOR(2))");
    sprintf(sql,"INSERT INTO items SELECT n, n%%3, n%%101, "
                "CASE WHEN n%%5=1 THEN 'bike' ELSE 'car' END, "
                "CASE WHEN n%%7=3 THEN 'POINT(4 4)' ELSE 'POINT(40 40)' END, "
                "'[' || CAST(n%%17 AS TEXT) || ',0]' FROM generate_series(1,%d) AS t(n)",ROWS);
    exec_sql(db,sql);
    exec_sql(db,"CREATE INDEX prices ON items(price)");
    exec_sql(db,"CREATE INDEX words ON items USING gin(to_tsvector('simple',body))");
    exec_sql(db,"CREATE INDEX places ON items USING rtree(site)");
    check(db,db_prepare(db,query,&s),query);
    exercise(db,s,&m,INTERSECTION);
    reservation(db,s,&m,0);
    reservation(db,s,&m,1);
    puts("Point reservations: resize and cold build failures recovered");
    db_finalize(s);
    ranked(db,&m);
    untyped(db,&m);
    if (db_close(db)!=DB_OK || m.live) {
        fprintf(stderr,"Allocator still holds %lu blocks after close\n",(unsigned long)m.live);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
