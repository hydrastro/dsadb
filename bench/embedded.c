#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef USE_SQLITE
#include <sqlite3.h>
typedef sqlite3_stmt statement;
static sqlite3 *db;
#define ENGINE "sqlite"
static void ok(int rc) { if(rc!=SQLITE_OK){fprintf(stderr,"%s\n",sqlite3_errmsg(db));exit(1);} }
static statement *prepare(const char *sql) { statement *s; ok(sqlite3_prepare_v2(db,sql,-1,&s,NULL)); return s; }
static void bind(statement *s,int i,int n) { ok(sqlite3_bind_int(s,i,n)); }
static long run(statement *s) {
    long sum=0; int rc;
    while ((rc=sqlite3_step(s))==SQLITE_ROW) sum+=sqlite3_column_int(s,0);
    if(rc!=SQLITE_DONE) ok(rc);
    ok(sqlite3_reset(s)); return sum;
}
#define finish sqlite3_finalize
#else
#include "db.h"
typedef db_stmt_t statement;
static db_t *db;
#define ENGINE "dsadb"
static void ok(int rc) { if(rc!=DB_OK){fprintf(stderr,"DSADB error %d\n",rc);exit(1);} }
static statement *prepare(const char *sql) { statement *s; ok(db_prepare(db,sql,&s)); return s; }
static void bind(statement *s,int i,int n) { ok(db_bind_integer(s,i,n)); }
static long run(statement *s) {
    long sum=0; size_t i; int rc; const db_batch_t *b;
    ok(db_execute(s));
    while ((rc=db_next(s,&b))==DB_ROW)
        for(i=0;i<b->row_count;i++) sum+=b->columns[0].integers[i];
    if(rc!=DB_DONE) ok(rc);
    return sum;
}
#define finish db_finalize
#endif
static double now(void) {
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)) exit(1);
    return t.tv_sec+t.tv_nsec/1e9;
}
static int compare(const void *a,const void *b) {
    double x=*(const double*)a,y=*(const double*)b;
    return (x>y)-(x<y);
}
int main(void) {
    static const char *names[]={"point","scan","topn","count"};
    static const char *queries[]={"SELECT v FROM t WHERE id=?","SELECT SUM(v) FROM t",
        "SELECT id FROM t ORDER BY v LIMIT 10","SELECT COUNT(*) FROM t"};
    int i,k,r,n,key; long sum; double start,times[2000]; statement *s;
#ifdef USE_SQLITE
    ok(sqlite3_open(":memory:",&db));
#else
    ok(db_open(NULL,&db));
#endif
    s=prepare("CREATE TABLE t(id INTEGER PRIMARY KEY,v INTEGER)");run(s);finish(s);
    s=prepare("INSERT INTO t VALUES(?,?)");
    for(i=0;i<10000;i++){bind(s,1,i);bind(s,2,(7919*i)%10000);run(s);} finish(s);
    for(k=0;k<4;k++){
        s=prepare(queries[k]); n=k==0||k==3?2000:80;
        for(r=0;r<3;r++){
            sum=0;
            for(i=-10;i<n;i++){
                key=((i+10)*7919)%10000;
                start=now(); if(k==0) bind(s,1,key);
                { long value=run(s); if(i>=0){times[i]=(now()-start)*1e6;sum+=value;} }
            }
            qsort(times,n,sizeof(double),compare);
            printf("{\"engine\":\"%s\",\"workload\":\"%s\",\"repeat\":%d,\"samples\":%d,\"p50_us\":%.4f,\"p95_us\":%.4f,\"checksum\":%ld}\n",
                   ENGINE,names[k],r,n,times[n/2],times[(95*n+99)/100-1],sum);
        }
        finish(s);
    }
#ifdef USE_SQLITE
    ok(sqlite3_close(db));
#else
    ok(db_close(db));
#endif
    return 0;
}
