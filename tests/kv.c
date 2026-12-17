/* Compile and exercise the public header independently of the Python API. */
#define _POSIX_C_SOURCE 200809L
#include "db.h"
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "kv.c:%d: %s\n", __LINE__, #x); \
    exit(EXIT_FAILURE); } } while (0)

static void exec_sql(db_t *db, const char *sql)
{
    db_stmt_t *s;
    CHECK(db_prepare(db, sql, &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
}

static db_status_t observe(void *user, size_t i, db_integer_hit_t hit, int changed)
{
    size_t *stop;
    stop = (size_t *)user;
    if (i == 0 || i == 2) CHECK(changed);
    if (i == 1) CHECK(hit.found && hit.valid && hit.value == 17 && !changed);
    if (i == 3) CHECK(!hit.found && !changed);
    return i == *stop ? DB_CANCELLED : DB_OK;
}

static void batches(db_t *db, db_kv_t *map)
{
    db_kv_op_t ops[] = {
        {DB_KV_PUT, 40, {0,0,0}, {17,1,1}},
        {DB_KV_GET, 40, {0,0,0}, {0,0,0}},
        {DB_KV_DELETE, 40, {0,0,0}, {0,0,0}},
        {DB_KV_CHECK, 40, {0,0,0}, {0,0,0}},
        {DB_KV_COMPARE_EXCHANGE, 40, {0,0,0}, {21,1,1}}
    };
    db_integer_hit_t hit;
    size_t stop, i;
    CHECK(db_kv_apply(map, NULL, 0, NULL, NULL, &i) == DB_OK && i == 0);
    CHECK(db_kv_apply(map, NULL, 1, NULL, NULL, NULL) == DB_ERROR);
    for (stop = 0; stop < 5; stop++) {
        CHECK(db_kv_apply(map, ops, 5, observe, &stop, &i) == DB_CANCELLED && i == stop);
        CHECK(!db_in_transaction(db));
        CHECK(db_kv_get(map, 40, &hit) == DB_OK && !hit.found);
    }
    CHECK(db_kv_apply(map, ops, 5, observe, &stop, &i) == DB_OK && i == 5);
    CHECK(db_kv_get(map, 40, &hit) == DB_OK && hit.found && hit.value == 21);
    exec_sql(db, "BEGIN");
    exec_sql(db, "SAVEPOINT dsadb_kv_batch");
    exec_sql(db, "UPDATE t SET v=44 WHERE k=40");
    stop = 2;
    CHECK(db_kv_apply(map, ops, 5, observe, &stop, &i) == DB_CANCELLED && i == stop);
    CHECK(db_kv_get(map, 40, &hit) == DB_OK && hit.value == 44);
    ops[3].expected.found = 1;
    CHECK(db_kv_apply(map, ops, 5, NULL, NULL, &i) == DB_CONSTRAINT && i == 3);
    CHECK(db_kv_get(map, 40, &hit) == DB_OK && hit.value == 44);
    ops[3].expected.found = 0;
    CHECK(db_kv_apply(map, ops, 1, NULL, NULL, &i) == DB_OK && i == 1);
    CHECK(db_kv_get(map, 40, &hit) == DB_OK && hit.value == 17);
    exec_sql(db, "ROLLBACK TO dsadb_kv_batch");
    CHECK(db_kv_get(map, 40, &hit) == DB_OK && hit.value == 21);
    exec_sql(db, "COMMIT");
    ops[4].action = (db_kv_action_t)100;
    CHECK(db_kv_apply(map, ops, 5, NULL, NULL, &i) == DB_RANGE && i == 4);
    CHECK(db_kv_get(map, 40, &hit) == DB_OK && hit.value == 21);
}

static void ranges(db_t *db, db_kv_t *map)
{
    db_kv_pair_t pairs[3];
    size_t n;
    long v;
    v = 12;
    exec_sql(db, "BEGIN");
    CHECK(db_kv_put(map, DB_INTEGER_MIN, &v) == DB_OK);
    CHECK(db_kv_put(map, -22, NULL) == DB_OK);
    CHECK(db_kv_put(map, DB_INTEGER_MAX, &v) == DB_OK);
    CHECK(db_kv_scan(map, DB_INTEGER_MIN, DB_INTEGER_MAX, 0, pairs, 3, &n) == DB_OK && n == 3);
    CHECK(pairs[0].key == DB_INTEGER_MIN && pairs[0].valid && pairs[0].value == 12);
    CHECK(pairs[1].key == -22 && !pairs[1].valid && !pairs[1].value);
    CHECK(pairs[2].key == 40 && pairs[2].value == 21);
    CHECK(db_kv_scan(map, 40, DB_INTEGER_MAX, 1, pairs, 3, &n) == DB_OK && n == 2);
    CHECK(pairs[0].key == DB_INTEGER_MAX && pairs[1].key == 40);
    CHECK(db_kv_scan(map, 40, 40, 1, pairs, 1, &n) == DB_OK && n == 1 && pairs[0].key == 40);
    CHECK(db_kv_scan(map, 41, 40, 0, pairs, 3, &n) == DB_OK && !n);
    CHECK(db_kv_scan(map, 1, 100, 0, NULL, 0, &n) == DB_OK && !n);
    CHECK(db_kv_scan(map, 1, 100, 0, NULL, 2, &n) == DB_ERROR && !n);
    CHECK(db_kv_scan(map, 1, 100, 0, pairs, DB_KV_ALL, &n) == DB_RANGE && !n);
    CHECK(db_kv_delete_range(map, DB_INTEGER_MIN, 40, 1, 2, &n) == DB_OK && n == 2);
    CHECK(db_kv_scan(map, DB_INTEGER_MIN, DB_INTEGER_MAX, 1, pairs, 3, &n) == DB_OK && n == 2);
    CHECK(pairs[0].key == DB_INTEGER_MAX && pairs[1].key == DB_INTEGER_MIN);
    CHECK(db_kv_delete_range(map, DB_INTEGER_MIN, DB_INTEGER_MAX, 0, 0, &n) == DB_OK && !n);
    CHECK(db_kv_delete_range(map, DB_INTEGER_MIN, DB_INTEGER_MAX, 0, DB_KV_ALL, &n) == DB_OK && n == 2);
    CHECK(db_kv_scan(map, DB_INTEGER_MIN, DB_INTEGER_MAX, 1, pairs, 3, &n) == DB_OK && !n);
    exec_sql(db, "ROLLBACK");
    CHECK(db_kv_scan(map, DB_INTEGER_MIN, DB_INTEGER_MAX, 0, pairs, 3, &n) == DB_OK && n == 1);
    CHECK(pairs[0].key == 40 && pairs[0].value == 21);
}

static void expiry(db_t *db)
{
    db_kv_t *map;
    db_kv_sweep_page_t page;
    db_integer_hit_t hit;
    size_t n;
    long value;
    int changed;
    char time[32];
    value = 7;
    exec_sql(db, "CREATE TABLE cache(until_at TIMESTAMP(6),v INT,k INT PRIMARY KEY)");
    CHECK(db_kv_open_expiring(db, "cache", "k", "v", "until_at", &map) == DB_OK);
    CHECK(db_set_clock(db, "2040-02-28 23:59:58.125") == DB_OK);
    CHECK(db_kv_put_ttl(map, 1, &value, 3) == DB_OK);
    CHECK(db_kv_deadline(map, 1, time, &changed) == DB_OK && changed);
    CHECK(strcmp(time, "2040-02-29 00:00:01.125") == 0);
    CHECK(db_kv_ttl(map, 1, &hit) == DB_OK && hit.found && hit.valid && hit.value == 3);
    CHECK(db_kv_persist(map, 1, &changed) == DB_OK && changed);
    CHECK(db_kv_deadline(map, 1, time, &changed) == DB_OK && changed && !*time);
    CHECK(db_kv_expire(map, 1, 3, &changed) == DB_OK && changed);
    CHECK(db_kv_put_ttl(map, 1, NULL, 0) == DB_RANGE);
    CHECK(db_kv_get(map, 1, &hit) == DB_OK && hit.found && hit.value == 7);
    CHECK(db_set_clock(db, "2040-02-29 00:00:01.125") == DB_OK);
    CHECK(db_kv_get(map, 1, &hit) == DB_OK && !hit.found);
    CHECK(db_kv_sweep_range(map, 2, 1, 10, &n) == DB_OK && n == 0);
    CHECK(db_kv_sweep_range(map, 1, 1, 0, &n) == DB_OK && n == 0);
    CHECK(db_kv_sweep_range(map, 2, 2, 10, &n) == DB_OK && n == 0);
    CHECK(db_kv_sweep_range(map, DB_INTEGER_MIN, DB_INTEGER_MAX, DB_KV_ALL, &n) == DB_RANGE && n == 0);
    exec_sql(db, "BEGIN");
    CHECK(db_kv_sweep_range(map, 1, 1, 10, &n) == DB_OK && n == 1);
    exec_sql(db, "ROLLBACK");
    CHECK(db_kv_sweep(map, 10, &n) == DB_OK && n == 1);
    CHECK(db_kv_sweep(map, 10, &n) == DB_OK && n == 0);
    CHECK(db_kv_put(map, DB_INTEGER_MIN, &value) == DB_OK);
    CHECK(db_kv_put_ttl(map, DB_INTEGER_MAX, NULL, 1) == DB_OK);
    CHECK(db_set_clock(db, "2040-02-29 00:00:02.125") == DB_OK);
    CHECK(db_kv_sweep_page(map, DB_INTEGER_MIN, DB_INTEGER_MAX, NULL, 1, &page) == DB_OK);
    CHECK(page.visited == 1 && page.deleted == 0 && page.has_next && page.next_after == DB_INTEGER_MIN);
    CHECK(db_kv_sweep_page(map, DB_INTEGER_MIN, DB_INTEGER_MAX, &page.next_after, 1, &page) == DB_OK);
    CHECK(page.visited == 1 && page.deleted == 1 && !page.has_next);
    CHECK(db_kv_sweep_page(map, DB_INTEGER_MIN, DB_INTEGER_MAX, NULL, DB_KV_ALL, &page) == DB_RANGE);
    CHECK(page.visited == 0 && page.deleted == 0 && !page.has_next);
    CHECK(db_set_clock(db, NULL) == DB_OK);
    db_kv_close(map);
}

static db_status_t clock_gap(void *user, size_t i, db_integer_hit_t hit, int changed)
{
    struct timespec delay;
    int rc;
    (void)hit;
    CHECK(changed);
    (*(size_t *)user)++;
    if (i == 0) {
        /* Larger than the clock resolution; sampling separately per map
         * would now produce unequal TIMESTAMP(6) deadlines. */
        delay.tv_sec = 0;
        delay.tv_nsec = 50000000L;
        do { rc = nanosleep(&delay, &delay); } while (rc != 0 && errno == EINTR);
        CHECK(rc == 0);
    }
    return DB_OK;
}

static db_status_t multi_cancel(void *user, size_t i, db_integer_hit_t hit, int changed)
{
    (void)user;
    (void)hit;
    CHECK(changed);
    return i == 1 ? DB_CANCELLED : DB_OK;
}

static void multi_batch(db_t *db)
{
    db_t *other_db;
    db_kv_t *a, *b, *other;
    db_kv_multi_op_t ops[] = {
        {NULL, {DB_KV_PUT_TTL, 1, {300,0,0}, {11,1,1}}},
        {NULL, {DB_KV_PUT_TTL, 2, {300,0,0}, {12,1,1}}}
    };
    db_integer_hit_t hit;
    char x[32], y[32];
    int found;
    size_t index, observations;
    CHECK(db_kv_apply_multi(db, NULL, 0, NULL, NULL, &index) == DB_OK && index == 0);
    CHECK(db_kv_apply_multi(db, NULL, 1, NULL, NULL, &index) == DB_ERROR && index == 1);
    exec_sql(db, "CREATE TABLE clock_a(k INT PRIMARY KEY,v INT,e TIMESTAMP(6))");
    exec_sql(db, "CREATE TABLE clock_b(k INT PRIMARY KEY,v INT,e TIMESTAMP(6))");
    CHECK(db_kv_open_expiring(db, "clock_a", "k", "v", "e", &a) == DB_OK);
    CHECK(db_kv_open_expiring(db, "clock_b", "k", "v", "e", &b) == DB_OK);
    CHECK(db_open(NULL, &other_db) == DB_OK);
    exec_sql(other_db, "CREATE TABLE unrelated(k INT PRIMARY KEY,v INT)");
    CHECK(db_kv_open(other_db, "unrelated", "k", "v", &other) == DB_OK);
    ops[0].map = a;
    ops[1].map = other;
    observations = 0;
    CHECK(db_kv_apply_multi(db, ops, 2, clock_gap, &observations, &index) == DB_STATE);
    CHECK(index == 1 && observations == 0 && !db_in_transaction(db));
    CHECK(db_kv_get(a, 1, &hit) == DB_OK && !hit.found);
    db_kv_close(other);
    CHECK(db_close(other_db) == DB_OK);
    ops[1].map = b;
    CHECK(db_kv_apply_multi(db, ops, 2, multi_cancel, NULL, &index) == DB_CANCELLED);
    CHECK(index == 1 && !db_in_transaction(db));
    CHECK(db_kv_get(a, 1, &hit) == DB_OK && !hit.found);
    CHECK(db_kv_get(b, 2, &hit) == DB_OK && !hit.found);

    CHECK(db_set_clock(db, NULL) == DB_OK);
    CHECK(db_kv_apply_multi(db, ops, 2, clock_gap, &observations, &index) == DB_OK);
    CHECK(index == 2 && observations == 2);
    CHECK(db_kv_deadline(a, 1, x, &found) == DB_OK && found && *x);
    CHECK(db_kv_deadline(b, 2, y, &found) == DB_OK && found && !strcmp(x, y));
    db_kv_close(a);
    db_kv_close(b);
}

int main(void)
{
    db_t *db;
    db_kv_t *map, *other;
    db_session_t *session;
    db_integer_hit_t out[5];
    db_integer_hit_t none = {0, 0, 0}, null_value = {0, 1, 0}, integer = {17, 1, 1};
    long keys[5] = {2, -17, 2, 4, 5};
    long value;
    int changed;
    CHECK(db_open(NULL, &db) == DB_OK);
    expiry(db);
    multi_batch(db);
    exec_sql(db, "CREATE TABLE t(v INT CHECK(v>=0),k INT PRIMARY KEY)");
    CHECK(db_kv_open(db, "t", "v", "k", &map) == DB_TYPE && map == NULL);
    CHECK(db_kv_open(db, "t", "k", "v", &map) == DB_OK);
    CHECK(db_close(db) == DB_BUSY);
    batches(db, map);
    ranges(db, map);
    value = 99;
    CHECK(db_kv_put(map, 2, &value) == DB_OK && db_kv_put(map, -17, NULL) == DB_OK);
    CHECK(db_kv_get_many(map, NULL, 0, NULL) == DB_OK);
    CHECK(db_kv_get_many(map, keys, 5, out) == DB_OK);
    CHECK(out[0].found && out[0].valid && out[0].value == value);
    CHECK(out[1].found && !out[1].valid && !out[1].value);
    CHECK(out[2].found && out[2].valid && out[2].value == value);
    CHECK(!out[3].found && !out[4].found);
    CHECK(db_kv_compare_exchange(map, 4, none, integer, &changed) == DB_OK && changed);
    CHECK(db_kv_compare_exchange(map, 4, none, null_value, &changed) == DB_OK && !changed);
    CHECK(db_kv_compare_exchange(map, 4, integer, null_value, &changed) == DB_OK && changed);
    CHECK(db_kv_compare_exchange(map, 4, null_value, none, &changed) == DB_OK && changed);
    CHECK(db_kv_compare_exchange(map, 4, none, none, &changed) == DB_RANGE && !changed);
    CHECK(db_kv_get(map, 4, out) == DB_OK && !out->found);
    CHECK(db_kv_delete(map, 4, &changed) == DB_OK && !changed);
    CHECK(db_kv_compare_exchange(map, -17, null_value, integer, &changed) == DB_OK && changed);
    CHECK(db_kv_compare_exchange(map, -17, integer, integer, &changed) == DB_OK && changed);
    CHECK(db_kv_compare_exchange(map, -17, integer, none, &changed) == DB_OK && changed);
    CHECK(db_kv_delete(map, 2, &changed) == DB_OK && changed);
    CHECK(db_kv_put(map, 2, &value) == DB_OK);
    value = -1;
    CHECK(db_kv_put(map, 2, &value) == DB_CONSTRAINT);
    if (LONG_MAX > DB_INTEGER_MAX) {
        value = LONG_MAX;
        CHECK(db_kv_put(map, 2, &value) == DB_RANGE);
        CHECK(db_kv_get(map, value, out) == DB_RANGE);
    }
    CHECK(db_kv_get(map, 2, out) == DB_OK && out->value == 99);
    CHECK(db_session_new(db, &session) == DB_OK);
    CHECK(db_session_use(db, session) == DB_OK);
    CHECK(db_kv_get(map, 2, out) == DB_STATE);
    CHECK(db_kv_open(db, "t", "k", "v", &other) == DB_STATE && other == NULL);
    CHECK(db_session_use(db, NULL) == DB_OK);
    CHECK(db_session_free(db, session) == DB_OK);
    CHECK(db_kv_get(map, 2, out) == DB_OK && out->value == 99);
    exec_sql(db, "DROP TABLE t");
    exec_sql(db, "CREATE TABLE t(k INT PRIMARY KEY,v INT)");
    CHECK(db_kv_put(map, 1, NULL) == DB_STATE);
    CHECK(db_kv_get(map, 1, out) == DB_STATE);
    db_kv_close(map);
    db_kv_close(NULL);
    CHECK(db_close(db) == DB_OK);
    puts("Embedded integer map passed");
    return 0;
}
