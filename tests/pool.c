/* Many threads writing one database through a pool (db_pool_open). Four
 * threads, each in a pool session of its own, insert rows keyed by a
 * serial column (RETURNING the id), bump counters they share, move money
 * between accounts in transaction blocks (a deadlock's victim rolls back
 * and tries again), and read the accounts' total, which every read must
 * see whole. Then every id is there once and each thread's rose, the
 * counters add up, the total holds, the copies answered reads and applied
 * writes. Then the threads move money in blocks under the pessimistic
 * scheduler, whose blocks lock the rows they change: a block waits for
 * the one that holds its row, a cycle of waits fails one (40P01), and
 * the total still holds. After the pool closes, and after the database
 * opens again, the rows are the same and the serial goes on from the
 * last value handed out.
 *
 * Usage: test-pool DIRECTORY (a new, empty one) */
#define _POSIX_C_SOURCE 200809L
#include "db.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "pool.c:%d: %s\n", __LINE__, #x); exit(EXIT_FAILURE); } } while (0)
#define THREADS 4
#define ROUNDS 300
#define ACCOUNTS 20

typedef struct collected {
    long values[64];
    int count;
} collected_t;

typedef struct parameters {
    long values[4];
    int count;
} parameters_t;

typedef struct call {
    parameters_t *parameters;
    collected_t *rows;
} call_t;

typedef struct worker {
    db_pool_t *pool;
    int index, pessimistic;
    long ids[ROUNDS];
    int id_count;
    long bumps;
    int bad_totals, failures, retries, reads;
    unsigned long seed;
} worker_t;

static long cell_long(const db_vector_t *v, size_t r)
{
    if (!v->valid[r]) return -1;
    if (v->integers) return v->integers[r];
    return strtol(v->texts[r].data, NULL, 10);
}

static int bind_all(void *user, db_stmt_t *stmt)
{
    call_t *c;
    int i;
    c = (call_t *)user;
    for (i = 0; c->parameters && i < c->parameters->count; i++)
        if (db_bind_integer(stmt, (size_t)i + 1, c->parameters->values[i]) != DB_OK) return 1;
    return 0;
}

static int take_rows(void *user, db_stmt_t *stmt, const db_batch_t *batch)
{
    call_t *c;
    size_t r, k;
    (void)stmt;
    c = (call_t *)user;
    if (!c->rows) return 0;
    for (r = 0; r < batch->row_count; r++)
        for (k = 0; k < batch->column_count && c->rows->count < 64; k++)
            c->rows->values[c->rows->count++] = cell_long(&batch->columns[k], r);
    return 0;
}

/* One statement in the session: its first rows' values in rows. */
static db_status_t run(db_pool_session_t *s, const char *sql, parameters_t *p, collected_t *rows, db_error_t *e)
{
    call_t c;
    c.parameters = p;
    c.rows = rows;
    if (rows) rows->count = 0;
    return db_pool_run(s, sql, bind_all, take_rows, &c, e);
}

static unsigned long next_random(unsigned long *seed)
{
    *seed = *seed * 1103515245UL + 12345UL;
    return (*seed >> 8) & 0xFFFFFFUL;
}

/* A transfer in a block: tried again after a deadlock or a failed step. */
static void transfer(worker_t *w, db_pool_session_t *s)
{
    parameters_t p;
    db_error_t e;
    int attempt, ok;
    long from, to;
    from = (long)(next_random(&w->seed) % ACCOUNTS) + 1;
    to = (long)(next_random(&w->seed) % ACCOUNTS) + 1;
    for (attempt = 0; attempt < 100; attempt++) {
        ok = run(s, "BEGIN", NULL, NULL, &e) == DB_OK;
        p.count = 2;
        p.values[0] = 7;
        p.values[1] = from;
        ok = ok && run(s, "UPDATE acct SET bal = bal - ? WHERE id = ?", &p, NULL, &e) == DB_OK;
        p.values[1] = to;
        ok = ok && run(s, "UPDATE acct SET bal = bal + ? WHERE id = ?", &p, NULL, &e) == DB_OK;
        ok = ok && run(s, "COMMIT", NULL, NULL, &e) == DB_OK;
        if (ok) return;
        CHECK(!strcmp(e.sqlstate, "40P01") || !strcmp(e.sqlstate, "40001") || !strcmp(e.sqlstate, "55P03"));
        CHECK(run(s, "ROLLBACK", NULL, NULL, &e) == DB_OK);
        w->retries++;
    }
    w->failures++;
}

static void *work(void *argument)
{
    worker_t *w;
    db_pool_session_t *s;
    parameters_t p;
    collected_t rows;
    db_error_t e;
    int i;
    w = (worker_t *)argument;
    CHECK(db_pool_session_open(w->pool, &s) == DB_OK);
    if (w->pessimistic) {
        /* Transfers alone, their blocks locking the rows they change. */
        CHECK(run(s, "SET concurrency_control = pessimistic", NULL, NULL, &e) == DB_OK);
        for (i = 0; i < ROUNDS / 2; i++) transfer(w, s);
        db_pool_session_close(s);
        return NULL;
    }
    for (i = 0; i < ROUNDS; i++) {
        p.count = 2;
        p.values[0] = w->index;
        p.values[1] = i;
        if (run(s, "INSERT INTO log (who, n) VALUES (?, ?) RETURNING id", &p, &rows, &e) == DB_OK) {
            CHECK(rows.count == 1);
            w->ids[w->id_count++] = rows.values[0];
        } else {
            fprintf(stderr, "insert: %s %s\n", e.sqlstate, e.message);
            w->failures++;
        }
        p.count = 1;
        p.values[0] = (long)(next_random(&w->seed) % 8) + 1;
        if (run(s, "UPDATE counters SET n = n + 1 WHERE id = ?", &p, NULL, &e) == DB_OK) w->bumps++;
        else {
            fprintf(stderr, "bump: %s %s\n", e.sqlstate, e.message);
            w->failures++;
        }
        if (i % 5 == 0) transfer(w, s);
        if (i % 3 == 0) {
            CHECK(run(s, "SELECT sum(bal), count(*) FROM acct", NULL, &rows, &e) == DB_OK);
            CHECK(rows.count == 2);
            if (rows.values[0] != 1000L * ACCOUNTS || rows.values[1] != ACCOUNTS) w->bad_totals++;
            p.count = 1;
            p.values[0] = w->index;
            CHECK(run(s, "SELECT count(*) FROM log WHERE who = ?", &p, &rows, &e) == DB_OK);
            CHECK(rows.count == 1 && rows.values[0] >= w->id_count);
            w->reads++;
        }
    }
    db_pool_session_close(s);
    return NULL;
}

static void exec(db_t *db, const char *sql)
{
    db_stmt_t *stmt;
    CHECK(db_prepare(db, sql, &stmt) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK);
    db_finalize(stmt);
}

static long value(db_t *db, const char *sql)
{
    db_stmt_t *stmt;
    const db_batch_t *batch;
    long v;
    CHECK(db_prepare(db, sql, &stmt) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW && batch->row_count == 1);
    v = cell_long(&batch->columns[0], 0);
    db_finalize(stmt);
    return v;
}

int main(int argc, char **argv)
{
    db_t *db;
    db_pool_t *pool;
    db_pool_session_t *s;
    db_pool_stats_t stats;
    collected_t rows;
    db_error_t e;
    worker_t workers[THREADS];
    pthread_t threads[THREADS];
    long total_bumps, top, *all;
    int k, i, n;
    if (argc != 2) return 2;
    CHECK(db_open_live(NULL, argv[1], &db) == DB_OK);
    exec(db, "CREATE TABLE log (id serial PRIMARY KEY, who int, n int)");
    exec(db, "CREATE TABLE counters (id int PRIMARY KEY, n int)");
    exec(db, "INSERT INTO counters SELECT x, 0 FROM generate_series(1, 8) x");
    exec(db, "CREATE TABLE acct (id int PRIMARY KEY, bal int)");
    exec(db, "INSERT INTO acct SELECT x, 1000 FROM generate_series(1, 20) x");
    CHECK(db_pool_open(db, 3, &pool) == DB_OK);
    db_pool_stats(pool, &stats);
    CHECK(stats.copies == 3);
    memset(workers, 0, sizeof(workers));
    for (k = 0; k < THREADS; k++) {
        workers[k].pool = pool;
        workers[k].index = k;
        workers[k].seed = 7919UL * (unsigned long)(k + 1);
        CHECK(pthread_create(&threads[k], NULL, work, &workers[k]) == 0);
    }
    for (k = 0; k < THREADS; k++) CHECK(pthread_join(threads[k], NULL) == 0);
    total_bumps = 0;
    all = (long *)malloc(sizeof(long) * THREADS * ROUNDS);
    CHECK(all != NULL);
    n = 0;
    for (k = 0; k < THREADS; k++) {
        CHECK(workers[k].failures == 0);
        CHECK(workers[k].bad_totals == 0);
        CHECK(workers[k].id_count == ROUNDS);
        for (i = 1; i < workers[k].id_count; i++) CHECK(workers[k].ids[i] > workers[k].ids[i - 1]);
        for (i = 0; i < workers[k].id_count; i++) all[n++] = workers[k].ids[i];
        total_bumps += workers[k].bumps;
    }
    for (i = 0; i < n; i++) {
        int j;
        for (j = i + 1; j < n; j++) CHECK(all[i] != all[j]);
    }
    free(all);
    CHECK(db_pool_session_open(pool, &s) == DB_OK);
    CHECK(run(s, "SELECT count(*), count(DISTINCT id), max(id) FROM log", NULL, &rows, &e) == DB_OK);
    CHECK(rows.count == 3 && rows.values[0] == THREADS * ROUNDS && rows.values[1] == THREADS * ROUNDS);
    top = rows.values[2];
    CHECK(run(s, "SELECT sum(n) FROM counters", NULL, &rows, &e) == DB_OK);
    CHECK(rows.count == 1 && rows.values[0] == total_bumps);
    CHECK(run(s, "SELECT sum(bal) FROM acct", NULL, &rows, &e) == DB_OK);
    CHECK(rows.count == 1 && rows.values[0] == 1000L * ACCOUNTS);
    /* One thread alone: no copy keeps the commits' records queued long. */
    for (i = 0; i < 500; i++)
        CHECK(run(s, "INSERT INTO counters VALUES (100, 0) ON CONFLICT (id) DO UPDATE SET n = 0", NULL, NULL, &e) ==
              DB_OK);
    db_pool_stats(pool, &stats);
    CHECK(stats.queued <= 100);
    /* An error on a copy is the database's own. */
    CHECK(run(s, "SELECT 1 / (n - n) FROM counters", NULL, &rows, &e) != DB_OK && !strcmp(e.sqlstate, "22012"));
    CHECK(run(s, "INSERT INTO acct VALUES (1, 0)", NULL, &rows, &e) != DB_OK && !strcmp(e.sqlstate, "23505"));
    db_pool_session_close(s);
    db_pool_stats(pool, &stats);
    CHECK(stats.reads > 0 && stats.applied > 0 && stats.database > 0);
    for (k = 0; k < THREADS; k++) {
        workers[k].pessimistic = 1;
        workers[k].failures = 0;
        CHECK(pthread_create(&threads[k], NULL, work, &workers[k]) == 0);
    }
    for (k = 0; k < THREADS; k++) CHECK(pthread_join(threads[k], NULL) == 0);
    for (k = 0; k < THREADS; k++) CHECK(workers[k].failures == 0);
    CHECK(db_pool_session_open(pool, &s) == DB_OK);
    CHECK(run(s, "SELECT sum(bal), count(*) FROM acct", NULL, &rows, &e) == DB_OK);
    CHECK(rows.count == 2 && rows.values[0] == 1000L * ACCOUNTS && rows.values[1] == ACCOUNTS);
    db_pool_session_close(s);
    db_pool_stats(pool, &stats);
    printf("pool: %lu reads and %lu writes on the copies, %lu rerun, %lu on the database, %lu waits, "
           "%d retries\n", stats.reads, stats.applied, stats.rerun, stats.database, stats.waits,
           workers[0].retries + workers[1].retries + workers[2].retries + workers[3].retries);
    db_pool_close(pool);
    /* The values the copies' ranges did not hand out came back. */
    CHECK(value(db, "INSERT INTO log (who, n) VALUES (9, 0) RETURNING id") == top + 1);
    CHECK(db_close(db) == DB_OK);
    CHECK(db_open_live(NULL, argv[1], &db) == DB_OK);
    CHECK(value(db, "SELECT count(*) FROM log") == THREADS * ROUNDS + 1);
    CHECK(value(db, "SELECT sum(n) FROM counters") == total_bumps);
    CHECK(value(db, "SELECT sum(bal) FROM acct") == 1000L * ACCOUNTS);
    CHECK(value(db, "INSERT INTO log (who, n) VALUES (9, 1) RETURNING id") == top + 2);
    CHECK(db_close(db) == DB_OK);
    printf("pool checks passed\n");
    return 0;
}
