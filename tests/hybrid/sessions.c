/* Relational expansion over two sessions on one handle. The paired
 * queries differ only by the two whole-partition window aggregates. */
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(db_t *db, db_status_t status, const char *action)
{
    if (status != DB_OK) {
        fprintf(stderr, "%s: %s (%s)\n", action, db_status_name(status),
                db_last_error(db)->message);
        exit(EXIT_FAILURE);
    }
}

static db_stmt_t *run(db_t *db, const char *sql)
{
    db_stmt_t *s = NULL;
    check(db, db_prepare(db, sql, &s), sql);
    check(db, db_execute(s), sql);
    return s;
}

static void exec_sql(db_t *db, const char *sql)
{
    db_finalize(run(db, sql));
}

static const char suppliers[] =
    "WITH allowed AS (SELECT src,dst FROM route WHERE permitted=1), "
    "suppliers AS (SELECT dst FROM allowed WHERE src=1 UNION ALL "
    "SELECT b.dst FROM allowed a JOIN allowed b ON a.dst=b.src WHERE a.src=1) ";
static const char columns[] = "SELECT pid, cents";
static const char windows[] =
    ", CAST(COUNT(*) OVER (PARTITION BY region) AS INTEGER), "
    "CAST(SUM(cents) OVER (PARTITION BY region) AS INTEGER)";
static const char product_query[] =
    " FROM items i WHERE tenant=1 AND cents<=500 AND to_tsvector('simple',body) @@ "
    "to_tsquery('simple','bike') AND ST_Intersects(site,ST_MakeEnvelope(0,0,10,10)) "
    "AND EXISTS (SELECT 1 FROM suppliers r WHERE r.dst=i.supplier) "
    "ORDER BY v <-> '[0,0]', pid LIMIT 2";

static db_search_stats_t check_query(db_t *db, const char *phase, int view, int totals)
{
    static const long result[3][2][4] = {
        {{2,200,1,200},{3,300,3,800}},
        {{1,105,3,805},{2,200,1,200}},
        {{3,300,3,800},{4,400,3,800}}
    };
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t st;
    db_search_stats_t counters;
    size_t i, j;
    char query[sizeof(suppliers)+sizeof(columns)+sizeof(windows)+sizeof(product_query)];
    size_t width = totals ? 4 : 2;
    int pos = 0;
    strcpy(query,suppliers);
    strcat(query,columns);
    if (totals) strcat(query,windows);
    strcat(query,product_query);
    s = run(db, query);
    while ((st=db_next(s,&b)) == DB_ROW) {
        if (b->column_count != width) exit(EXIT_FAILURE);
        for (i=0; i<b->row_count; ++i) {
            for (j=0; j<width; ++j) {
                const db_vector_t *c = &b->columns[j];
                if (pos>=2 || c->type!=DB_INTEGER || !c->valid[i] ||
                    c->integers[i]!=result[view][pos][j]) {
                    fprintf(stderr,"%s: mismatch at row %d column %lu\n",
                            phase,pos+1,(unsigned long)j+1);
                    exit(EXIT_FAILURE);
                }
            }
            ++pos;
        }
    }
    if (st != DB_DONE) check(db,st,phase);
    if (pos != 2) {
        fprintf(stderr,"%s: got %d rows, expected 2\n", phase,pos);
        exit(EXIT_FAILURE);
    }
    db_search_stats(s,&counters);
    db_finalize(s);
    return counters;
}

static void verify(db_t *db, const char *phase, int view)
{
    db_search_stats_t rank, totals;
    rank = check_query(db,phase,view,0);
    totals = check_query(db,phase,view,1);
    if (rank.text_used != totals.text_used || rank.spatial_used != totals.spatial_used ||
        rank.range_used != totals.range_used || rank.candidates != totals.candidates) {
        fprintf(stderr,"%s: window changed the input access path or candidate count\n",phase);
        exit(EXIT_FAILURE);
    }
}

/* A prepared LIMIT and OFFSET must not truncate the input to the windows.
 * On the same handle, alternate the switch and rebind a selective ceiling
 * and a word with no hits. Reducing the ceiling leaves products 1 and 2. */
static void rebind(db_t *db)
{
    static const char select_totals[] =
        "SELECT pid, CAST(COUNT(*) OVER () AS INTEGER), CAST(SUM(cents) OVER () AS INTEGER) "
        "FROM items i WHERE tenant=1 AND cents<=? AND to_tsvector('simple',body) @@ "
        "to_tsquery('simple',?) AND ST_Intersects(site,ST_MakeEnvelope(0,0,10,10)) "
        "AND EXISTS (SELECT 1 FROM suppliers r WHERE r.dst=i.supplier) "
        "ORDER BY v <-> '[0,0]', pid LIMIT ? OFFSET ?";
    static const int enabled[] = {0,1,1,1,0,1};
    db_stmt_t *s;
    const db_batch_t *b;
    db_search_stats_t stats;
    db_status_t status;
    char sql[sizeof(suppliers)+sizeof(select_totals)];
    int n, small, empty;
    size_t i;
    const char *word;
    strcpy(sql,suppliers);
    strcat(sql,select_totals);
    check(db,db_prepare(db,sql,&s),"prepare totals");
    for (n=0; n<6; ++n) {
        small = n==2;
        empty = n==3;
        word = empty ? "unmatched" : "bike";
        exec_sql(db,enabled[n] ? "SET hybrid_search=on" : "SET hybrid_search=off");
        check(db,db_bind_integer(s,1,small ? 220 : 500),"price");
        check(db,db_bind_text(s,2,word,strlen(word)),"word");
        check(db,db_bind_integer(s,3,1),"limit");
        check(db,db_bind_integer(s,4,1),"offset");
        check(db,db_execute(s),"execute totals");
        status = db_next(s,&b);
        if (!empty) {
            if (status!=DB_ROW || b->row_count!=1 || b->column_count!=3) exit(EXIT_FAILURE);
            for (i=0; i<3; ++i)
                if (b->columns[i].type!=DB_INTEGER || !b->columns[i].valid[0]) exit(EXIT_FAILURE);
            if (b->columns[0].integers[0]!=(small ? 1 : 3) ||
                b->columns[1].integers[0]!=(small ? 2 : 4) ||
                b->columns[2].integers[0]!=(small ? 300 : 1000)) {
                fprintf(stderr,"incomplete totals on rebind %d\n",n);
                exit(EXIT_FAILURE);
            }
            status = db_next(s,&b);
        }
        if (status!=DB_DONE) exit(EXIT_FAILURE);
        db_search_stats(s,&stats);
        if ((!enabled[n] && (stats.text_used || stats.spatial_used)) ||
            (enabled[n] && !small && !empty &&
             (!stats.range_used || !stats.text_used || !stats.spatial_used))) {
            fprintf(stderr,"unexpected access on rebind %d\n",n);
            exit(EXIT_FAILURE);
        }
        db_reset(s);
    }
    db_finalize(s);
}

/* Mixed windows and running frames can use the indexes. Expressions,
 * computed filters and volatile predicates retain their old plans. */
static void fallback(db_t *db)
{
    static const char *const expressions[] = {
        "ROW_NUMBER() OVER (ORDER BY pid), COUNT(*) OVER ()",
        "SUM(cents) OVER (ORDER BY pid ROWS UNBOUNDED PRECEDING)",
        "SUM(cents + 1) OVER ()",
        "COUNT(*) FILTER (WHERE tenant=1) OVER ()",
        "COUNT(*) OVER ()",
        "SUM(cents) OVER (ORDER BY pid+1 ROWS UNBOUNDED PRECEDING)",
        "LAG(cents+1) OVER (ORDER BY pid)"
    };
    static const char from[] =
        " FROM items WHERE cents<=500 AND to_tsvector('simple',body) @@ "
        "to_tsquery('simple','bike') AND ST_Intersects(site,ST_MakeEnvelope(0,0,10,10))";
    db_stmt_t *s;
    size_t i;
    char sql[400];
    for (i=0; i<sizeof(expressions)/sizeof(expressions[0]); ++i) {
        sprintf(sql,"SELECT %s%s%s",expressions[i],from,i==4 ? " AND random()>=0" : "");
        check(db,db_prepare(db,sql,&s),sql);
        if ((strstr(db_explain(s),"IF hybrid_search")!=NULL)!=(i<2)) {
            fprintf(stderr,"unexpected hybrid plan for %s\n",sql);
            exit(EXIT_FAILURE);
        }
        db_finalize(s);
    }
}

static void scenario(int indexed, int extra)
{
    db_t *db;
    db_session_t *a, *b;
    int i;
    char sql[160];
    printf("%s, initial price-range count %d\n",
           indexed ? "Indexed schema, hybrid_search on" : "Plain schema, hybrid_search off",
           9+extra);
    if (db_open(NULL,&db)!=DB_OK) exit(EXIT_FAILURE);
    check(db,db_session_new(db,&a),"reader");
    check(db,db_session_new(db,&b),"writer");
    check(db,db_session_use(db,b),"use writer");
    exec_sql(db,indexed ? "SET hybrid_search=on" : "SET hybrid_search=off");
    exec_sql(db,"CREATE TABLE route(src INTEGER,dst INTEGER,permitted INTEGER)");
    exec_sql(db,"INSERT INTO route VALUES(1,2,1),(1,2,1),(2,3,1),(1,4,1),"
                "(4,3,1),(3,7,1),(1,8,0)");
    exec_sql(db,"CREATE TABLE items(pid INTEGER PRIMARY KEY,tenant INTEGER,"
                "supplier INTEGER,region INTEGER,cents INTEGER,body TEXT,site TEXT,v VECTOR(2))");
    exec_sql(db,"INSERT INTO items VALUES"
                "(1,1,2,1,100,'bike','POINT(5 4)','[3,0]'),"
                "(2,1,3,2,200,'bike','POINT(0 0)','[1,0]'),"
                "(3,1,4,1,300,'bike','POINT(10 10)','[0,2]'),"
                "(4,1,2,1,400,'bike','POINT(1 1)','[2,0]'),"
                "(5,2,2,1,100,'bike','POINT(1 1)','[0,0]'),"
                "(7,1,7,1,100,'bike','POINT(1 1)','[0,0]'),"
                "(8,1,8,1,100,'bike','POINT(1 1)','[0,0]')");
    exec_sql(db,"INSERT INTO items VALUES"
                "(9,1,2,1,100,'car','POINT(1 1)','[0,0]'),"
                "(10,1,2,1,100,'bike','POINT(11 1)','[0,0]'),"
                "(11,1,2,1,501,'bike','POINT(1 1)','[0,0]')");
    /* Add nonmatching rows. Keep result rows fixed across the threshold. */
    for (i=0; i<extra; ++i) {
        sprintf(sql,"INSERT INTO items VALUES(%d,1,2,1,120,'car','POINT(1 1)','[0,0]')",20+i);
        exec_sql(db,sql);
    }
    if (indexed) {
        exec_sql(db,"CREATE INDEX price ON items(cents)");
        exec_sql(db,"CREATE INDEX terms ON items USING gin(to_tsvector('simple',body))");
        exec_sql(db,"CREATE INDEX geo ON items USING rtree(site)");
    }
    check(db,db_session_use(db,a),"use reader");
    exec_sql(db,indexed ? "SET hybrid_search=on" : "SET hybrid_search=off");
    if (indexed && extra==8) {
        rebind(db);
        fallback(db);
    }
    exec_sql(db,"BEGIN ISOLATION LEVEL REPEATABLE READ");
    verify(db,"reader before commit",0);
    check(db,db_session_use(db,b),"use writer");
    exec_sql(db,"BEGIN");
    exec_sql(db,"UPDATE items SET cents=105,v='[0,0]' WHERE pid=1");
    exec_sql(db,"COMMIT");
    verify(db,"writer after commit",1);
    check(db,db_session_use(db,a),"use reader");
    verify(db,"reader after other commit",0);
    exec_sql(db,"SAVEPOINT mark_a");
    exec_sql(db,"DELETE FROM items WHERE pid=2");
    verify(db,"read own delete",2);
    exec_sql(db,"ROLLBACK TO SAVEPOINT mark_a");
    verify(db,"after rollback to savepoint",0);
    exec_sql(db,"COMMIT");
    verify(db,"next snapshot",1);
    check(db,db_session_use(db,NULL),"release");
    check(db,db_session_free(db,a),"free reader");
    check(db,db_session_free(db,b),"free writer");
    if (db_close(db)!=DB_OK) exit(EXIT_FAILURE);
}

int main(void)
{
    int extra;
    for (extra=6; extra<=8; ++extra) {
        scenario(0,extra);
        scenario(1,extra);
    }
    puts("Windowed hybrid search: 72 result checks, 6 rebinds, 2 ordered plans and 5 fallbacks passed");
    return EXIT_SUCCESS;
}
