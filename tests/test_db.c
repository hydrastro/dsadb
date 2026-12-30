#define _POSIX_C_SOURCE 200809L
#include "db.h"
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <locale.h>

static unsigned long checks;
static db_t *diagnostic_db;

static unsigned long failed_checks;

/* DSADB_TEST_CONTINUE=1: report every failed check and go on (to see all
 * a mode such as DSADB_EVICT_TORTURE changes in one run). */
static void check(int ok, const char *expression, int line)
{
    const db_error_t *error;
    const char *go_on;
    checks++;
    if (ok) return;
    fprintf(stderr, "test_db.c:%d: %s\n", line, expression);
    error = db_last_error(diagnostic_db);
    if (error != NULL)
        fprintf(stderr, "%s at %lu: %s\n", db_status_name(error->code),
                (unsigned long)error->offset, error->message);
    go_on = getenv("DSADB_TEST_CONTINUE");
    if (go_on && *go_on && *go_on != '0') {
        failed_checks++;
        return;
    }
    exit(EXIT_FAILURE);
}
#define CHECK(x) check((x), #x, __LINE__)

static db_t *open_db(const db_config_t *config)
{
    db_t *db;
    CHECK(db_open(config, &db) == DB_OK);
    diagnostic_db = db;
    return db;
}

static void close_db(db_t *db)
{
    CHECK(db_close(db) == DB_OK);
    diagnostic_db = NULL;
}

static db_stmt_t *prepare(db_t *db, const char *sql)
{
    db_stmt_t *stmt;
    CHECK(db_prepare(db, sql, &stmt) == DB_OK);
    return stmt;
}

static size_t execute(db_t *db, const char *sql)
{
    db_stmt_t *stmt;
    size_t changes;
    stmt = prepare(db, sql);
    if (db_execute(stmt) != DB_OK) {
        fprintf(stderr, "statement: %s\n", sql);
        CHECK(0);
    }
    changes = db_changes(stmt);
    db_finalize(stmt);
    return changes;
}

static size_t row_count(db_t *db, const char *sql)
{
    db_stmt_t *stmt;
    const db_batch_t *batch;
    db_status_t status;
    size_t count;
    stmt = prepare(db, sql);
    CHECK(db_execute(stmt) == DB_OK);
    count = 0;
    while ((status = db_next(stmt, &batch)) == DB_ROW) count += batch->row_count;
    CHECK(status == DB_DONE);
    CHECK(batch == NULL);
    db_finalize(stmt);
    return count;
}

static void scalar(db_t *db, const char *sql, db_type_t type, long expected)
{
    db_stmt_t *stmt;
    const db_batch_t *batch;
    stmt = prepare(db, sql);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->column_count == 1 && batch->row_count == 1);
    CHECK((batch->columns[0].valid[0] != 0) == (type != DB_NULL));
    if (type != DB_NULL) {
        if (batch->columns[0].type != type) fprintf(stderr, "scalar's type: %s\n", sql);
        CHECK(batch->columns[0].type == type);
        if (batch->columns[0].integers[0] != expected)
            fprintf(stderr, "scalar's value %ld: %s\n", batch->columns[0].integers[0], sql);
        CHECK(batch->columns[0].integers[0] == expected);
    }
    CHECK(db_next(stmt, &batch) == DB_DONE);
    db_finalize(stmt);
}

/* A one-row, one-column INTEGER query's value (-1 for NULL). */
static long scalar_integer(db_t *db, const char *sql)
{
    db_stmt_t *stmt;
    const db_batch_t *batch;
    long value;
    stmt = prepare(db, sql);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->column_count == 1 && batch->row_count == 1);
    value = batch->columns[0].valid[0] ? batch->columns[0].integers[0] : -1;
    CHECK(db_next(stmt, &batch) == DB_DONE);
    db_finalize(stmt);
    return value;
}

static void expect_error(db_t *db, const char *sql, db_status_t expected)
{
    db_status_t status;
    db_stmt_t *stmt;
    const db_batch_t *batch;
    status = db_prepare(db, sql, &stmt);
    if (status == DB_OK) {
        status = db_execute(stmt);
        if (status == DB_OK && db_column_count(stmt) != 0) {
            do { status = db_next(stmt, &batch); } while (status == DB_ROW);
        }
        db_finalize(stmt);
    }
    if (status != expected) fprintf(stderr, "expected status %d, got %d: %s\n", (int)expected, (int)status, sql);
    CHECK(status == expected);
    CHECK(db_last_error(db)->code == expected);
}

static void test_expressions(void)
{
    db_t *db;
    db_stmt_t *stmt;
    const db_batch_t *batch;
    const char *truth[3];
    char sql[160];
    int a;
    int b;
    int expected;
    db = open_db(NULL);
    scalar(db, "SELECT 1 + 2 * 3", DB_INTEGER, 7);
    scalar(db, "SELECT (1+2)*3 - 10/3", DB_INTEGER, 6);
    scalar(db, "SELECT -7/3", DB_INTEGER, -2);
    scalar(db, "SELECT 7/-3", DB_INTEGER, -2);
    scalar(db, "SELECT -7/-3", DB_INTEGER, 2);
    scalar(db, "SELECT -2147483648", DB_INTEGER, DB_INTEGER_MIN);
    scalar(db, "SELECT -2147483648 * 1", DB_INTEGER, DB_INTEGER_MIN);
    scalar(db, "SELECT 0 * -2147483648", DB_INTEGER, 0);
    scalar(db, "SELECT -2147483648 / -2147483648", DB_INTEGER, 1);
    scalar(db, "SELECT 2147483647 + -2147483648", DB_INTEGER, -1);
    scalar(db, "SELECT -2147483648 - -2147483648", DB_INTEGER, 0);
    scalar(db, "SELECT NOT 1 = 2 AND TRUE", DB_BOOLEAN, 1);
    scalar(db, "SELECT FALSE OR TRUE AND FALSE", DB_BOOLEAN, 0);
    scalar(db, "SELECT NULL = NULL", DB_NULL, 0);
    scalar(db, "SELECT NULL IS NULL", DB_BOOLEAN, 1);
    scalar(db, "SELECT NULL IS NOT NULL", DB_BOOLEAN, 0);
    scalar(db, "SELECT NOT NULL", DB_NULL, 0);
    scalar(db, "SELECT 5 + NULL", DB_NULL, 0);
    scalar(db, "SELECT 'a' < 'aa'", DB_BOOLEAN, 1);
    scalar(db, "SELECT 'Z' < 'a'", DB_BOOLEAN, 1);
    scalar(db, "/*lead*/ SELECT +4 /*middle*/ ; --tail", DB_INTEGER, 4);
    truth[0] = "FALSE"; truth[1] = "TRUE"; truth[2] = "NULL";
    for (a = 0; a < 3; a++) for (b = 0; b < 3; b++) {
        sprintf(sql, "SELECT %s AND %s", truth[a], truth[b]);
        expected = a == 0 || b == 0 ? 0 : a == 2 || b == 2 ? 2 : 1;
        scalar(db, sql, expected == 2 ? DB_NULL : DB_BOOLEAN, expected);
        sprintf(sql, "SELECT %s OR %s", truth[a], truth[b]);
        expected = a == 1 || b == 1 ? 1 : a == 2 || b == 2 ? 2 : 0;
        scalar(db, sql, expected == 2 ? DB_NULL : DB_BOOLEAN, expected);
    }
    stmt = prepare(db, "SELECT 'it''s; -- text' AS \"a\"\"b\"");
    CHECK(strcmp(db_column_name(stmt, 0), "a\"b") == 0);
    CHECK(db_column_name(stmt, 1) == NULL);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->columns[0].texts[0].size == 13);
    CHECK(memcmp(batch->columns[0].texts[0].data, "it's; -- text", 13) == 0);
    db_finalize(stmt);
    scalar(db, "SELECT 2147483648 > 2147483647", DB_BOOLEAN, 1);
    expect_error(db, "SELECT 2147483647+1", DB_RANGE);
    expect_error(db, "SELECT -2147483648-1", DB_RANGE);
    expect_error(db, "SELECT -(-2147483648)", DB_RANGE);
    expect_error(db, "SELECT -2147483648 / -1", DB_RANGE);
    expect_error(db, "SELECT 65536 * 65536", DB_RANGE);
    expect_error(db, "SELECT 1/0", DB_RANGE);
    expect_error(db, "SELECT 1 + TRUE", DB_TYPE);
    /* A quoted string beside a number reads as one (an untyped literal);
     * a typed string does not. */
    expect_error(db, "SELECT CAST('1' AS VARCHAR(5)) = 1", DB_TYPE);
    expect_error(db, "SELECT 'x' = 1", DB_TYPE);
    expect_error(db, "SELECT 1 WHERE 1", DB_TYPE);
    expect_error(db, "SELECT NOT 1", DB_TYPE);
    expect_error(db, "SELECT *", DB_TYPE);
    expect_error(db, "SELECT 1; SELECT 2", DB_SYNTAX);
    expect_error(db, "SELECT 1 /*unfinished", DB_SYNTAX);
    expect_error(db, "SELECT 'unfinished", DB_SYNTAX);
    CHECK(row_count(db, "SELECT 1 ORDER BY 1") == 1);
    expect_error(db, "SELECT 1 LIMIT -1", DB_RANGE);
    CHECK(row_count(db, "SELECT 1 WHERE NULL") == 0);
    CHECK(row_count(db, "SELECT 1 LIMIT 0") == 0);
    close_db(db);
}

static void test_tables_and_bindings(void)
{
    db_t *db;
    db_stmt_t *stmt;
    db_stmt_t *writer;
    db_stmt_t *second;
    const db_batch_t *batch;
    db_config_t config;
    db_memory_stats_t before;
    db_memory_stats_t after;
    char text[3];
    char sql[128];
    size_t i;
    db_config_init(&config); config.batch_rows = 2;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, label TEXT NOT NULL, b BOOLEAN, n INTEGER)");
    CHECK(execute(db, "INSERT INTO t VALUES (1,'one',TRUE,10),(2,'two',FALSE,NULL),(3,'three',NULL,30)") == 3);
    CHECK(row_count(db, "SELECT * FROM t") == 3);
    CHECK(row_count(db, "SELECT id FROM t WHERE b") == 1);
    CHECK(row_count(db, "SELECT id FROM t WHERE NOT b") == 1);
    CHECK(row_count(db, "SELECT id FROM t WHERE n IS NOT NULL") == 2);
    CHECK(row_count(db, "SELECT id FROM t LIMIT 2 OFFSET 2") == 1);
    scalar(db, "SELECT n FROM t WHERE id = 1", DB_INTEGER, 10);
    expect_error(db, "INSERT INTO t VALUES (4,'four',TRUE,40),(1,'duplicate',FALSE,0)", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO t VALUES (4,'four',TRUE,40),(4,'duplicate',FALSE,0)", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO t VALUES (4,'four',TRUE,40),(5,NULL,FALSE,0)", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO t VALUES (4,'four',TRUE,40),(5,'five',FALSE,1/0)", DB_RANGE);
    expect_error(db, "INSERT INTO t VALUES (4,'four',TRUE,40),(5,5,FALSE,0)", DB_TYPE);
    expect_error(db, "INSERT INTO t VALUES (NULL,'nil',TRUE,0)", DB_CONSTRAINT);
    /* Fewer values go to the first columns, as in PostgreSQL: label is
     * then missing (a new key, so no duplicate fails it instead); more
     * values than columns are refused, and so are fewer than a list names. */
    expect_error(db, "INSERT INTO t VALUES (4)", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO t VALUES (6,'six',TRUE,60,0)", DB_TYPE);
    expect_error(db, "INSERT INTO t(id, label) VALUES (4)", DB_TYPE);
    expect_error(db, "CREATE TABLE t(a INTEGER)", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE dup(a INTEGER, A TEXT)", DB_CONSTRAINT);
    expect_error(db, "SELECT missing FROM t", DB_NOT_FOUND);
    CHECK(row_count(db, "SELECT * FROM t") == 3);
    CHECK(row_count(db, "SELECT id FROM t WHERE id = 4") == 0);
    stmt = prepare(db, "SELECT label FROM t WHERE ? = id");
    CHECK(strcmp(db_explain(stmt), "SEARCH USING INTEGER PRIMARY KEY") == 0);
    CHECK(db_parameter_count(stmt) == 1);
    CHECK(db_execute(stmt) == DB_STATE);
    CHECK(db_bind_integer(stmt, 0, 1) == DB_RANGE);
    CHECK(db_bind_integer(stmt, 2, 1) == DB_RANGE);
    CHECK(db_bind_integer(stmt, 1, 2) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_bind_integer(stmt, 1, 3) == DB_BUSY);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->row_count == 1);
    CHECK(memcmp(batch->columns[0].texts[0].data, "two", 3) == 0);
    CHECK(db_next(stmt, &batch) == DB_DONE);
    CHECK(db_bind_null(stmt, 1) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_DONE);
    CHECK(db_bind_text(stmt, 1, "two", 3) == DB_OK);
    CHECK(db_execute(stmt) == DB_TYPE);
    CHECK(db_clear_bindings(stmt) == DB_OK);
    CHECK(db_execute(stmt) == DB_STATE);
    db_finalize(stmt);
    stmt = prepare(db, "INSERT INTO t VALUES (?, ?, ?, ?)");
    text[0] = 'a'; text[1] = '\0'; text[2] = 'b';
    CHECK(db_bind_integer(stmt, 1, DB_INTEGER_MIN) == DB_OK);
    CHECK(db_bind_text(stmt, 2, text, sizeof(text)) == DB_OK);
    CHECK(db_bind_boolean(stmt, 3, 42) == DB_OK);
    CHECK(db_bind_null(stmt, 4) == DB_OK);
    memset(text, 'x', sizeof(text));
    CHECK(db_execute(stmt) == DB_OK && db_changes(stmt) == 1);
    db_finalize(stmt);
    stmt = prepare(db, "SELECT label, b FROM t WHERE id = -2147483648");
    CHECK(strcmp(db_explain(stmt), "SEARCH USING INTEGER PRIMARY KEY") == 0);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->columns[0].texts[0].size == 3);
    CHECK(memcmp(batch->columns[0].texts[0].data, "a\0b", 3) == 0);
    CHECK(batch->columns[1].integers[0] == 1);
    db_finalize(stmt);
    strcpy(sql, "SELECT 17 AS retained");
    stmt = prepare(db, sql);
    memset(sql, 'x', strlen(sql));
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->columns[0].integers[0] == 17);
    CHECK(strcmp(db_column_name(stmt, 0), "retained") == 0);
    db_finalize(stmt);
    writer = prepare(db, "INSERT INTO t VALUES (9,'nine',TRUE,90)");
    stmt = prepare(db, "SELECT * FROM t");
    second = prepare(db, "SELECT id FROM t");
    CHECK(db_next(stmt, &batch) == DB_STATE);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_execute(second) == DB_OK);
    CHECK(db_close(db) == DB_BUSY);
    CHECK(db_next(stmt, &batch) == DB_ROW && batch->row_count == 2);
    CHECK(db_execute(writer) == DB_BUSY);
    db_reset(stmt);
    CHECK(db_execute(writer) == DB_BUSY);
    db_cancel(second);
    CHECK(db_next(second, &batch) == DB_CANCELLED);
    CHECK(batch == NULL);
    CHECK(db_execute(writer) == DB_OK);
    CHECK(db_next(writer, &batch) == DB_DONE);
    db_finalize(writer); db_finalize(second); db_finalize(stmt);
    stmt = prepare(db, "EXPLAIN SELECT id FROM t WHERE id = ?");
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->columns[0].type == DB_TEXT);
    CHECK(batch->columns[0].texts[0].size == strlen(db_explain(stmt)));
    db_finalize(stmt);
    execute(db, "CREATE TABLE \"Weird table\" (\"X\" TEXT)");
    execute(db, "INSERT INTO \"Weird table\" VALUES ('it''s'),(''),(NULL)");
    CHECK(row_count(db, "SELECT \"X\" FROM \"Weird table\" WHERE \"X\" IS NULL") == 1);
    db_memory_stats(db, &before);
    for (i = 0; i < 50; i++) scalar(db, "SELECT n FROM t WHERE id = 1", DB_INTEGER, 10);
    db_memory_stats(db, &after);
    /* (Rows that leave and come back change what is used.) */
    if (!getenv("DSADB_EVICT_TORTURE")) CHECK(before.used == after.used);
    CHECK(after.peak <= after.limit);
    close_db(db);
}

typedef union allocation_header {
    size_t bytes;
    long double number;
    void *pointer;
    void (*function)(void);
} allocation_header_t;

typedef struct fault_allocator {
    size_t calls;
    size_t fail_at;
    size_t blocks;
    size_t bytes;
} fault_allocator_t;

static void *fault_allocate(size_t size, void *user)
{
    fault_allocator_t *fault;
    allocation_header_t *header;
    fault = (fault_allocator_t *)user;
    fault->calls++;
    if (fault->fail_at != 0 && fault->calls == fault->fail_at) return NULL;
    header = (allocation_header_t *)malloc(sizeof(*header) + size);
    if (header == NULL) return NULL;
    header->bytes = size;
    fault->blocks++; fault->bytes += size;
    return header + 1;
}

static void fault_release(void *pointer, void *user)
{
    fault_allocator_t *fault;
    allocation_header_t *header;
    if (pointer == NULL) return;
    fault = (fault_allocator_t *)user;
    header = (allocation_header_t *)pointer - 1;
    CHECK(fault->blocks != 0 && fault->bytes >= header->bytes);
    fault->blocks--; fault->bytes -= header->bytes;
    free(header);
}

static int graph_stop(void *user)
{
    size_t *left;
    left = (size_t *)user;
    return --*left == 0;
}

static void test_graph_allocations(int batch)
{
    static const char *sql = "SELECT 0,id,0,0 FROM gv UNION ALL SELECT 1,id,src,dst FROM ge";
    db_t *db;
    db_stmt_t *s;
    db_config_t config;
    fault_allocator_t fault;
    static const db_graph_pair_t pairs[] = {
        {-3,50}, {40,20}, {10,10}, {-3,50}, {49,60}, {50,-3}, {40,11}
    };
    db_graph_path_t path, paths[7];
    size_t distances[7];
    db_status_t status;
    size_t nth, calls, i, failures;
    failures = 0;
    for (nth = 1; nth < 512; nth++) {
        memset(&fault, 0, sizeof(fault));
        db_config_init(&config);
        config.allocate = fault_allocate;
        config.release = fault_release;
        config.allocator_user = &fault;
        db = open_db(&config);
        execute(db, "CREATE TABLE gv(id INT PRIMARY KEY)");
        execute(db, "CREATE TABLE ge(id INT PRIMARY KEY,src INT,dst INT)");
        execute(db, "INSERT INTO gv SELECT value FROM generate_series(-3,50)");
        execute(db, "INSERT INTO ge SELECT value,value,value+1 FROM generate_series(-3,49)");
        s = prepare(db, sql);
        fault.calls = 0;
        fault.fail_at = nth;
        if (batch == 2)
            status = db_graph_distances(s, pairs, 7, DB_GRAPH_EITHER, (size_t)-1, distances);
        else if (batch)
            status = db_graph_shortest_paths(s, pairs, 7, DB_GRAPH_EITHER, (size_t)-1, paths);
        else status = db_graph_shortest_path(s, -3, 50, DB_GRAPH_EITHER, (size_t)-1, &path);
        calls = fault.calls;
        fault.fail_at = 0;
        if (batch == 2) {
            if (status == DB_OK) {
                CHECK(distances[0] == 53 && distances[1] == 20 && distances[2] == 0);
                CHECK(distances[3] == 53 && distances[4] == DB_GRAPH_UNREACHABLE);
                CHECK(distances[5] == 53 && distances[6] == 29);
            } else {
                CHECK(status == DB_NOMEM);
                for (i = 0; i < 7; i++) CHECK(distances[i] == DB_GRAPH_UNREACHABLE);
                failures++;
            }
        } else if (batch && status == DB_OK) {
            CHECK(paths[0].count == 107 && paths[3].count == 107 && paths[0].ids != paths[3].ids);
            CHECK(!memcmp(paths[0].ids, paths[3].ids, 107 * sizeof(long)));
            CHECK(paths[1].count == 41 && paths[1].ids[40] == 20);
            CHECK(paths[2].count == 1 && paths[2].ids[0] == 10);
            CHECK(!paths[4].count && !paths[4].ids);
            CHECK(paths[5].count == 107 && paths[5].ids[106] == -3);
            CHECK(paths[6].count == 59 && paths[6].ids[58] == 11);
            for (i = 0; i < 7; i++) db_graph_path_destroy(db, &paths[i]);
        } else if (batch) {
            CHECK(status == DB_NOMEM);
            for (i = 0; i < 7; i++) CHECK(!paths[i].ids && !paths[i].count);
            failures++;
        } else if (status == DB_OK) {
            CHECK(path.ids && path.count == 107);
            for (i = 0; i < path.count; i++) CHECK(path.ids[i] == (long)(i / 2) - 3);
            db_graph_path_destroy(db, &path);
        } else {
            CHECK(status == DB_NOMEM && !path.ids && !path.count);
            failures++;
        }
        /* An error releases the cursor and the same projection is reusable. */
        CHECK(db_graph_shortest_path(s, 50, -3, DB_GRAPH_IN, 52, &path) == DB_OK);
        CHECK(!path.count && !path.ids);
        if (nth > calls) {
            CHECK(db_graph_shortest_paths(s, NULL, 0, DB_GRAPH_OUT, 0, NULL) == DB_OK);
            CHECK(db_graph_distances(s, NULL, 0, DB_GRAPH_OUT, 0, NULL) == DB_OK);
            CHECK(db_graph_distances(s, pairs, 7, DB_GRAPH_OUT, 0, NULL) == DB_STATE);
            i = 1;
            db_set_progress_handler(db, 1, graph_stop, &i);
            CHECK(db_graph_distances(s, pairs, 7, DB_GRAPH_IN, 53, distances) == DB_CANCELLED);
            for (i = 0; i < 7; i++) CHECK(distances[i] == DB_GRAPH_UNREACHABLE);
            i = 1;
            db_set_progress_handler(db, 1, graph_stop, &i);
            CHECK(db_graph_shortest_path(s, 50, -3, DB_GRAPH_IN, 53, &path) == DB_CANCELLED);
            CHECK(!path.ids && !path.count);
            db_set_progress_handler(db, 0, NULL, NULL);
            CHECK(db_graph_shortest_path(s, 50, -3, DB_GRAPH_IN, 53, &path) == DB_OK);
            CHECK(path.count == 107 && path.ids[0] == 50 && path.ids[106] == -3);
            db_graph_path_destroy(db, &path);
        }
        db_finalize(s);
        close_db(db);
        CHECK(!fault.blocks && !fault.bytes);
        if (nth > calls) break;
    }
    CHECK(nth < 512 && failures > 0);
    printf("%s allocation failures checked: %lu\n",
           batch == 2 ? "graph distance" : batch ? "graph batch" : "graph", (unsigned long)failures);
}

static void test_allocation_failures(void)
{
    db_t *db;
    db_stmt_t *stmt;
    db_config_t config;
    db_memory_stats_t memory;
    fault_allocator_t fault;
    const db_batch_t *batch;
    db_status_t status;
    size_t nth;
    size_t i;
    size_t swept;
    int phase;
    char sql[128];
    const char *insert;
    insert = "INSERT INTO t VALUES (20,'twenty'),(21,'21'),(22,'22'),(23,'23'),"
             "(24,'24'),(25,'25'),(26,'26'),(27,'27'),(28,'28'),(29,'29'),(30,'30'),(31,'31')";
    swept = 0;
    for (phase = 0; phase < 8; phase++) {
        for (nth = 1; nth < 300; nth++) {
            memset(&fault, 0, sizeof(fault));
            db_config_init(&config);
            config.allocate = fault_allocate; config.release = fault_release;
            config.allocator_user = &fault;
            stmt = NULL;
            if (phase == 0) {
                fault.fail_at = nth;
                status = db_open(&config, &db);
            } else {
                db = open_db(&config);
                execute(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, s TEXT NOT NULL)");
                execute(db, "INSERT INTO t VALUES (1,'1'),(2,'2'),(3,'3'),(4,'4'),(5,'5'),"
                            "(6,'6'),(7,'7'),(8,'8'),(9,'9'),(10,'10'),(11,'11')");
                if (phase == 2) {
                    for (i = 0; i < 27; i++) {
                        sprintf(sql, "CREATE TABLE other%lu (x INTEGER)", (unsigned long)i);
                        execute(db, sql);
                    }
                    stmt = prepare(db, "CREATE TABLE fresh(id INTEGER PRIMARY KEY, s TEXT)");
                } else if (phase == 3) stmt = prepare(db, insert);
                else if (phase == 4) stmt = prepare(db, "SELECT id+1, s, id IS NULL FROM t");
                else if (phase == 5) {
                    stmt = prepare(db, "SELECT ?");
                    CHECK(db_bind_text(stmt, 1, "old", 3) == DB_OK);
                }
                fault.calls = 0; fault.fail_at = nth;
                if (phase == 1)
                    status = db_prepare(db, "SELECT id+1 AS n, s FROM t WHERE id > ? AND s <> 'z' LIMIT 4", &stmt);
                else if (phase == 5) status = db_bind_text(stmt, 1, "replacement", 11);
                else if (phase == 6) status = db_prepare(db, insert, &stmt);
                else if (phase == 7) status = db_prepare(db, "CREATE TABLE fresh(id INTEGER PRIMARY KEY, s TEXT)", &stmt);
                else status = db_execute(stmt);
            }
            fault.fail_at = 0;
            CHECK(status == DB_OK || status == DB_NOMEM);
            if (phase == 0 && status != DB_OK) CHECK(db == NULL);
            if (db != NULL) {
                diagnostic_db = db;
                if (phase == 2) CHECK(row_count(db, "SELECT id FROM t") == 11);
                if (phase == 3) {
                    CHECK(db_changes(stmt) == (status == DB_OK ? 12 : 0));
                    CHECK(row_count(db, "SELECT id FROM t") == (status == DB_OK ? 23 : 11));
                    CHECK(row_count(db, "SELECT id FROM t WHERE id = 20") == (status == DB_OK ? 1 : 0));
                }
                if (phase == 5) {
                    CHECK(db_execute(stmt) == DB_OK);
                    CHECK(db_next(stmt, &batch) == DB_ROW);
                    CHECK(batch->columns[0].texts[0].size == (status == DB_OK ? 11 : 3));
                    CHECK(memcmp(batch->columns[0].texts[0].data,
                                 status == DB_OK ? "replacement" : "old", status == DB_OK ? 11 : 3) == 0);
                }
                db_finalize(stmt);
                if (phase == 2) {
                    if (status == DB_OK) execute(db, "INSERT INTO fresh VALUES (1,'ok')");
                    else execute(db, "CREATE TABLE fresh(id INTEGER PRIMARY KEY, s TEXT)");
                }
                db_memory_stats(db, &memory);
                CHECK(memory.used == fault.bytes && memory.peak <= memory.limit);
                close_db(db);
            }
            CHECK(fault.blocks == 0 && fault.bytes == 0);
            if (status == DB_OK) break;
            swept++;
        }
        CHECK(nth < 300);
    }
    printf("allocation failures checked: %lu\n", (unsigned long)swept);
}

static void test_insert_targets(void)
{
    db_t *db;
    db_stmt_t *stmt;
    db = open_db(NULL);
    execute(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, label TEXT, \"B\" BOOLEAN)");
    CHECK(execute(db, "INSERT INTO t(\"B\",id) VALUES (TRUE,4),(FALSE,5)") == 2);
    scalar(db, "SELECT label FROM t WHERE id=4", DB_NULL, 0);
    scalar(db, "SELECT \"B\" FROM t WHERE id=5", DB_BOOLEAN, 0);
    expect_error(db, "INSERT INTO t(id,ID) VALUES (1,2)", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO t(id,b) VALUES (1,2)", DB_NOT_FOUND);
    /* An omitted INTEGER primary key continues after the largest key. */
    CHECK(execute(db, "INSERT INTO t(label) VALUES ('generated key')") == 1);
    scalar(db, "SELECT id FROM t WHERE label = 'generated key'", DB_INTEGER, 6);
    CHECK(execute(db, "DELETE FROM t WHERE id = 6") == 1);
    expect_error(db, "INSERT INTO t(id) VALUES (3,4)", DB_TYPE);
    expect_error(db, "INSERT INTO t(id) VALUES (3),(4)", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO t(id) VALUES (3),('x')", DB_TYPE);
    expect_error(db, "INSERT INTO t() VALUES (4)", DB_SYNTAX);
    CHECK(row_count(db, "SELECT * FROM t") == 2);
    stmt = prepare(db, "INSERT INTO t(label,id) VALUES (?,?)");
    CHECK(db_bind_text(stmt, 1, "a", 1) == DB_OK);
    CHECK(db_bind_integer(stmt, 2, 3) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK && db_changes(stmt) == 1);
    CHECK(db_bind_integer(stmt, 2, 6) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK && db_changes(stmt) == 1);
    db_finalize(stmt);
    close_db(db);
}

static void write_image(const char *path, const unsigned char *data, size_t n)
{
    FILE *f;
    f = fopen(path, "wb");
    CHECK(f != NULL);
    CHECK(fwrite(data, 1, n, f) == n);
    CHECK(fclose(f) == 0);
}

/* Recompute the v1 envelope CRC so schema and row validation run as well. */
static void seal_page(unsigned char *page)
{
    size_t i;
    int bit;
    unsigned long crc;
    crc = 0xffffffffUL;
    for (i = 0; i < 4092; i++) {
        crc ^= page[i];
        for (bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1UL) ? 0xedb88320UL : 0UL);
    }
    crc ^= 0xffffffffUL;
    for (i = 4092; i < 4096; i++) { page[i] = (unsigned char)crc; crc >>= 8; }
}

static void test_snapshot_format(const char *path)
{
    /* Independent v1 golden page. The CRC was calculated with zlib.crc32. */
    static const unsigned char payload[] = {
        1,0,0,0, 1,'t', 3, 2,'i','d',1,3, 1,'v',3,0, 1,'b',2,0,
        2,0,0,0, 1,0,0,0,128, 1,3,0,0,0,'A',0,'B', 1,0,
        1,255,255,255,127, 1,0,0,0,0, 0
    };
    static const struct {
        size_t offset;
        unsigned char value;
        db_status_t expected;
    } changes[] = {
        {4, 2, DB_FORMAT},       /* Unknown layout version. */
        {8, 1, DB_CORRUPT},      /* Page in the wrong position. */
        {12, sizeof(payload) + 1, DB_CORRUPT},  /* Trailing payload. */
        {1000, 1, DB_CORRUPT},   /* Nonzero padding. */
        {21, 0, DB_CORRUPT},     /* NUL in table name. */
        {22, 65, DB_CORRUPT},    /* Too many columns. */
        {30, 7, DB_CORRUPT},     /* Undefined column type. */
        {33, 'v', DB_CORRUPT},   /* Duplicate column name. */
        {35, 3, DB_CORRUPT},     /* Second primary key. */
        {40, 0, DB_CORRUPT},     /* NULL primary key. */
        {46, 255, DB_CORRUPT},   /* Text length beyond image. */
        {54, 2, DB_CORRUPT}      /* Invalid boolean. */
    };
    unsigned char page[4096], copy[4096];
    size_t i;
    db_t *db;
    db_stmt_t *stmt;
    const db_batch_t *batch;
    FILE *f;
    memset(page, 0, sizeof(page));
    memcpy(page, "DSDB", 4);
    page[4] = 1; page[12] = (unsigned char)sizeof(payload);
    memcpy(page + 16, payload, sizeof(payload));
    memcpy(page + 4092, "\xae\x0b\xe3\xc3", 4);
    write_image(path, page, sizeof(page));
    CHECK(db_open_snapshot(NULL, path, &db) == DB_OK);
    diagnostic_db = db;
    stmt = prepare(db, "SELECT v,b FROM t WHERE id = -2147483648");
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW && batch->row_count == 1);
    CHECK(batch->columns[0].valid[0] && batch->columns[0].texts[0].size == 3);
    CHECK(memcmp(batch->columns[0].texts[0].data, "A\0B", 3) == 0);
    CHECK(batch->columns[1].valid[0] && batch->columns[1].integers[0] == 0);
    db_finalize(stmt);
    CHECK(row_count(db, "SELECT id FROM t WHERE v='' AND b IS NULL AND id=2147483647") == 1);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    close_db(db);
    f = fopen(path, "rb"); CHECK(f != NULL);
    CHECK(fread(copy, 1, sizeof(copy), f) == sizeof(copy));
    CHECK(memcmp(copy, page, sizeof(page)) == 0 && fgetc(f) == EOF);
    CHECK(fclose(f) == 0);
    for (i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
        memcpy(copy, page, sizeof(copy));
        copy[changes[i].offset] = changes[i].value;
        seal_page(copy); write_image(path, copy, sizeof(copy));
        CHECK(db_open_snapshot(NULL, path, &db) == changes[i].expected && db == NULL);
    }
    memcpy(copy, page, sizeof(copy));
    memcpy(copy + 56, copy + 41, 4); /* Duplicate row key. */
    seal_page(copy); write_image(path, copy, sizeof(copy));
    CHECK(db_open_snapshot(NULL, path, &db) == DB_CORRUPT && db == NULL);
    CHECK(db_open_snapshot_reader(NULL, path, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_CORRUPT);
    CHECK(db_integrity_check(db) == DB_CORRUPT);
    close_db(db);
    page[16] ^= 1;
    write_image(path, page, sizeof(page));
    CHECK(db_open_snapshot(NULL, path, &db) == DB_CORRUPT && db == NULL);
    write_image(path, page, sizeof(page) - 1);
    CHECK(db_open_snapshot(NULL, path, &db) == DB_CORRUPT && db == NULL);
    write_image(path, page, 0);
    CHECK(db_open_snapshot(NULL, path, &db) == DB_CORRUPT && db == NULL);
}

static void test_typed_snapshot(const char *path)
{
    static const unsigned char payload[] = {
        1,0,0,0, 1,'t', 2, 1,'k',1,19, 1,'c',3,8, 2,0,0,0,
        1,0,0,0, 1,0,128, 1,3,0,0,0,195,169,32
    };
    static const struct { size_t offset; unsigned char value; } invalid[] = {
        {10,11}, /* CHAR flag on integer key. */
        {14,12}, /* Conflicting VARCHAR and CHAR flags. */
        {14,24}, /* SMALLINT flag on text. */
        {15,0},  /* Zero fixed width. */
        {15,3},  /* Stored character count below the declared width. */
        {15,1},  /* Stored character count above the declared width. */
        {32,255} /* Invalid UTF-8. */
    };
    unsigned char page[4096], copy[4096];
    db_t *db;
    size_t i;
    FILE *f;
    memset(page, 0, sizeof(page));
    memcpy(page, "DSDB", 4);
    page[4] = 1; page[12] = (unsigned char)sizeof(payload);
    memcpy(page + 16, payload, sizeof(payload));
    seal_page(page); write_image(path, page, sizeof(page));
    CHECK(db_open_snapshot(NULL, path, &db)==DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT OCTET_LENGTH(c) FROM t WHERE k=-32768", DB_INTEGER, 3);
    CHECK(db_save_snapshot(db, path)==DB_OK);
    close_db(db);
    f = fopen(path, "rb"); CHECK(f != NULL);
    CHECK(fread(copy, 1, sizeof(copy), f)==sizeof(copy));
    CHECK(!memcmp(page, copy, sizeof(page)) && fgetc(f)==EOF);
    CHECK(fclose(f)==0);
    for (i=0; i<sizeof(invalid)/sizeof(invalid[0]); i++) {
        memcpy(copy, page, sizeof(copy));
        copy[16 + invalid[i].offset] = invalid[i].value;
        seal_page(copy); write_image(path, copy, sizeof(copy));
        CHECK(db_open_snapshot(NULL, path, &db)==DB_CORRUPT && db==NULL);
    }
}

static void test_snapshot_roundtrip(const char *path)
{
    static char text[18327];
    db_t *db, *loaded;
    db_stmt_t *stmt;
    const db_batch_t *batch;
    db_config_t config;
    size_t i;
    for (i = 0; i < sizeof(text); i++) text[i] = (char)(i % 247);
    db = open_db(NULL);
    execute(db, "CREATE TABLE \"Mixed name\"(k INT PRIMARY KEY, p TEXT NOT NULL, b BOOLEAN)");
    execute(db, "CREATE TABLE empty(i INTEGER)");
    stmt = prepare(db, "INSERT INTO \"Mixed name\"(p,k,b) VALUES (?,7,TRUE)");
    CHECK(db_bind_text(stmt, 1, text, sizeof(text)) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK);
    db_finalize(stmt);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    close_db(db);
    db_config_init(&config); config.memory_limit = 16384;
    CHECK(db_open_snapshot(&config, path, &loaded) == DB_LIMIT && loaded == NULL);
    CHECK(db_open_snapshot(NULL, path, &loaded) == DB_OK);
    diagnostic_db = loaded;
    CHECK(row_count(loaded, "SELECT * FROM empty") == 0);
    stmt = prepare(loaded, "SELECT p FROM \"Mixed name\" WHERE k=7");
    CHECK(strcmp(db_explain(stmt), "SEARCH USING INTEGER PRIMARY KEY") == 0);
    CHECK(db_execute(stmt) == DB_OK && db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->columns[0].valid[0] && batch->columns[0].texts[0].size == sizeof(text));
    CHECK(memcmp(batch->columns[0].texts[0].data, text, sizeof(text)) == 0);
    db_finalize(stmt);
    expect_error(loaded, "INSERT INTO \"Mixed name\"(p,k) VALUES ('duplicate',7)", DB_CONSTRAINT);
    expect_error(loaded, "INSERT INTO \"Mixed name\"(k) VALUES (8)", DB_CONSTRAINT);
    execute(loaded, "INSERT INTO empty VALUES (42)");
    close_db(loaded);
    CHECK(db_open_snapshot(NULL, path, &loaded) == DB_OK);
    diagnostic_db = loaded;
    CHECK(row_count(loaded, "SELECT * FROM empty") == 0);
    close_db(loaded);
    CHECK(truncate(path, 4096 * 4) == 0);
    CHECK(db_open_snapshot(NULL, path, &loaded) == DB_CORRUPT && loaded == NULL);
}

static void test_snapshot_page_boundaries(const char *path)
{
    /* This one-row schema has 20 bytes preceding the text value. */
    static const size_t lengths[] = {4055, 4056, 4057, 8131, 8132, 8133};
    static char text[8133];
    size_t i, n;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    struct stat info;
    memset(text, 'x', sizeof(text));
    for (i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        n = lengths[i];
        db = open_db(NULL);
        execute(db, "CREATE TABLE t(s TEXT)");
        s = prepare(db, "INSERT INTO t VALUES (?)");
        CHECK(db_bind_text(s, 1, text, n) == DB_OK && db_execute(s) == DB_OK);
        db_finalize(s);
        CHECK(db_save_snapshot(db, path) == DB_OK);
        close_db(db);
        CHECK(stat(path, &info) == 0);
        CHECK((unsigned long)info.st_size == ((20 + n + 4075) / 4076) * 4096);
        CHECK(db_open_snapshot(NULL, path, &db) == DB_OK);
        diagnostic_db = db;
        s = prepare(db, "SELECT s FROM t");
        CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
        CHECK(b->columns[0].valid[0] && b->columns[0].texts[0].size == n);
        CHECK(memcmp(text, b->columns[0].texts[0].data, n) == 0);
        db_finalize(s); close_db(db);
    }
}

static void test_snapshot_allocations(const char *path, int indexed)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db, *loaded;
    db_status_t status;
    size_t nth, failures;
    db_config_init(&config);
    memset(&fault, 0, sizeof(fault));
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, s TEXT)");
    execute(db, "INSERT INTO t VALUES (1,'one'),(2,'two')");
    for (nth = 1; nth < 300; nth++) {
        fault.calls = 0; fault.fail_at = nth;
        status = indexed ? db_save_indexed_snapshot(db, path) : db_save_snapshot(db, path);
        if (status == DB_OK) break;
        CHECK(status == DB_NOMEM);
        CHECK(db_open_snapshot(NULL, path, &loaded) == DB_OK);
        expect_error(loaded, "SELECT * FROM t", DB_NOT_FOUND);
        CHECK(db_close(loaded) == DB_OK);
    }
    CHECK(nth < 300); failures = nth - 1;
    fault.fail_at = 0;
    close_db(db);
    CHECK(fault.blocks == 0 && fault.bytes == 0);
    for (nth = 1; nth < 300; nth++) {
        fault.calls = 0; fault.fail_at = nth;
        status = db_open_snapshot(&config, path, &loaded);
        if (status == DB_OK) break;
        CHECK(status == DB_NOMEM && loaded == NULL);
        CHECK(fault.blocks == 0 && fault.bytes == 0);
    }
    CHECK(nth < 300); failures += nth - 1;
    fault.fail_at = 0; diagnostic_db = loaded;
    CHECK(row_count(loaded, "SELECT * FROM t") == 2);
    close_db(loaded);
    CHECK(fault.blocks == 0 && fault.bytes == 0);
    printf("snapshot allocation failures checked: %lu\n", (unsigned long)failures);
}

/* Interleaved prepared cursors have independent frames and batch text.
 * Exercise every allocation during open and during sorted group execution. */
static void test_page_cursors(const char *path, int indexed)
{
    db_t *db;
    db_stmt_t *one, *all;
    const db_batch_t *a, *b;
    db_config_t config;
    db_page_scan_stats_t stats;
    fault_allocator_t fault;
    db_status_t rc;
    size_t i;
    db_config_init(&config);
    config.batch_rows = 1;
    memset(&fault, 0, sizeof(fault));
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    for (i = 1; i < 500; i++) {
        fault.calls = 0; fault.fail_at = i;
        rc = db_open_snapshot_reader(&config, path, &db);
        if (rc == DB_OK) break;
        CHECK(rc == DB_NOMEM && !db && !fault.blocks);
    }
    CHECK(i < 500);
    fault.fail_at = 0; diagnostic_db = db;
    CHECK(db_checkpoint(db) == DB_STATE && db_vacuum(db) == DB_STATE);
    CHECK(db_save_snapshot(db, path) == DB_STATE);
    one = prepare(db, "SELECT s FROM t WHERE ROW_ID()=?");
    all = prepare(db, "SELECT s FROM t ORDER BY ROW_ID()");
    CHECK(db_bind_integer(one, 1, 2) == DB_OK && db_execute(one) == DB_OK);
    CHECK(db_execute(all) == DB_OK && db_next(all, &a) == DB_ROW);
    CHECK(db_next(one, &b) == DB_ROW && !memcmp(b->columns[0].texts[0].data, "two", 3));
    CHECK(!memcmp(a->columns[0].texts[0].data, "one", 3));
    db_cancel(all);
    CHECK(db_next(all, &a) == DB_CANCELLED);
    CHECK(!memcmp(b->columns[0].texts[0].data, "two", 3));
    CHECK(db_next(one, &b) == DB_DONE);
    db_page_scan_stats(one, &stats);
    CHECK(stats.base_rows == (indexed ? 1UL : 2UL) && stats.ranges == 1 && stats.page_reads > 0);
    CHECK(db_bind_null(one, 1) == DB_OK && db_execute(one) == DB_OK && db_next(one, &b) == DB_DONE);
    db_page_scan_stats(one, &stats); CHECK(!stats.base_rows);
    CHECK(db_execute(all) == DB_OK && db_next(all, &a) == DB_ROW);
    db_finalize(one); db_finalize(all);
    for (i = 1; i < 500; i++) {
        fault.calls = 0; fault.fail_at = i;
        rc = db_integrity_check(db);
        if (rc == DB_OK) break;
        CHECK(rc == DB_NOMEM);
    }
    CHECK(i < 500);
    fault.fail_at = 0;
    all = prepare(db, "SELECT b.s FROM t a FULL JOIN t b USING(id)");
    for (i = 1; i < 500; i++) {
        fault.calls = 0; fault.fail_at = i;
        rc = db_execute(all);
        if (rc == DB_OK) {
            do { rc = db_next(all, &a); } while (rc == DB_ROW);
        }
        if (rc == DB_DONE && fault.calls < i) break;
        CHECK(rc == DB_NOMEM || rc == DB_DONE);
        fault.fail_at = 0;
        db_reset(all);
    }
    CHECK(i < 500);
    fault.fail_at = 0;
    db_finalize(all);
    db_set_sort_memory(db, 1);
    all = prepare(db, "SELECT s,MAX(s),COUNT(DISTINCT s) FROM t GROUP BY s ORDER BY s");
    for (i = 1; i < 1000; i++) {
        fault.calls = 0; fault.fail_at = i;
        rc = db_execute(all);
        if (rc == DB_OK) {
            do { rc = db_next(all, &a); } while (rc == DB_ROW);
        }
        if (rc == DB_DONE && fault.calls < i) break;
        CHECK(rc == DB_NOMEM || rc == DB_DONE);
        fault.fail_at = 0;
        db_reset(all);
    }
    CHECK(i < 1000);
    fault.fail_at = 0;
    db_finalize(all);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
}

static void test_snapshots(void)
{
    char dir[] = "dsadb-test-XXXXXX";
    char path[64];
    db_t *db;
    CHECK(mkdtemp(dir) != NULL);
    sprintf(path, "%s/snapshot", dir);
    CHECK(db_open_snapshot(NULL, path, &db) == DB_NOT_FOUND && db == NULL);
    test_snapshot_format(path);
    test_typed_snapshot(path);
    test_snapshot_roundtrip(path);
    test_snapshot_page_boundaries(path);
    test_snapshot_allocations(path, 0);
    test_page_cursors(path, 0);
    test_snapshot_allocations(path, 1);
    test_page_cursors(path, 1);
    CHECK(remove(path) == 0);
    CHECK(rmdir(dir) == 0);
}

static void test_transactions(void)
{
    db_t *db;
    db_stmt_t *stale, *read, *write, *control;
    const db_batch_t *batch;
    db = open_db(NULL);
    CHECK(!db_in_transaction(db));
    expect_error(db, "COMMIT", DB_STATE);
    execute(db, "START TRANSACTION");
    CHECK(db_in_transaction(db));
    expect_error(db, "BEGIN", DB_STATE);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, n INT NOT NULL, s TEXT, b BOOLEAN)");
    CHECK(execute(db, "INSERT INTO t VALUES (1,10,'a',TRUE),(2,20,'b',NULL),(3,30,'c',FALSE)") == 3);
    execute(db, "SAVEPOINT outermark");
    CHECK(execute(db, "UPDATE t SET id=4-id, n=id") == 3);
    scalar(db, "SELECT n FROM t WHERE id=1", DB_INTEGER, 3);
    expect_error(db, "UPDATE t SET id=3 WHERE id=1", DB_CONSTRAINT);
    expect_error(db, "UPDATE t SET id=42", DB_CONSTRAINT);
    expect_error(db, "UPDATE t SET n=10/(id-2)", DB_RANGE);
    expect_error(db, "UPDATE t SET n=NULL", DB_CONSTRAINT);
    expect_error(db, "UPDATE t SET n='wrong' WHERE FALSE", DB_TYPE);
    expect_error(db, "UPDATE t SET n=1,N=2", DB_CONSTRAINT);
    expect_error(db, "UPDATE t SET x=1", DB_NOT_FOUND);
    expect_error(db, "DELETE FROM t WHERE n", DB_TYPE);
    scalar(db, "SELECT n FROM t WHERE id=1", DB_INTEGER, 3);
    execute(db, "SAVEPOINT outermark");
    CHECK(execute(db, "DELETE FROM t WHERE b") == 1);
    execute(db, "ROLLBACK WORK TO SAVEPOINT outermark");
    CHECK(row_count(db, "SELECT * FROM t") == 3);
    execute(db, "RELEASE outermark");
    execute(db, "ROLLBACK TO outermark");
    scalar(db, "SELECT n FROM t WHERE id=1", DB_INTEGER, 10);
    expect_error(db, "ROLLBACK TO absent", DB_NOT_FOUND);
    CHECK(db_save_snapshot(db, "unused") == DB_STATE);
    execute(db, "COMMIT WORK");
    CHECK(!db_in_transaction(db));
    execute(db, "BEGIN WORK");
    execute(db, "SAVEPOINT s");
    execute(db, "CREATE TABLE scratch(x TEXT)");
    stale = prepare(db, "SELECT * FROM scratch");
    execute(db, "ROLLBACK TO s");
    CHECK(strcmp(db_column_name(stale, 0), "x") == 0);
    execute(db, "CREATE TABLE scratch(y BOOLEAN)");
    CHECK(db_execute(stale) == DB_STATE);
    db_finalize(stale);
    execute(db, "INSERT INTO scratch VALUES (TRUE)");
    read = prepare(db, "SELECT * FROM t");
    control = prepare(db, "ROLLBACK");
    CHECK(db_execute(read) == DB_OK && db_next(read, &batch) == DB_ROW);
    CHECK(db_execute(control) == DB_BUSY);
    db_reset(read);
    CHECK(db_execute(control) == DB_OK);
    CHECK(db_execute(read) == DB_OK);
    db_finalize(read); db_finalize(control);
    expect_error(db, "SELECT * FROM scratch", DB_NOT_FOUND);
    write = prepare(db, "UPDATE t SET n=? WHERE id=?");
    CHECK(strcmp(db_explain(write), "SEARCH USING INTEGER PRIMARY KEY") == 0);
    CHECK(db_bind_integer(write, 1, 45) == DB_OK && db_bind_integer(write, 2, 1) == DB_OK);
    CHECK(db_execute(write) == DB_OK && db_changes(write) == 1);
    CHECK(db_bind_null(write, 2) == DB_OK && db_execute(write) == DB_OK && !db_changes(write));
    CHECK(db_bind_boolean(write, 1, 1) == DB_OK && db_execute(write) == DB_TYPE);
    db_finalize(write);
    CHECK(execute(db, "DELETE FROM t WHERE b IS NULL") == 1);
    CHECK(row_count(db, "SELECT * FROM t") == 2);
    scalar(db, "SELECT n FROM t WHERE id=1", DB_INTEGER, 45);
    execute(db, "BEGIN");
    execute(db, "DELETE FROM t");
    CHECK(execute(db, "UPDATE t SET n=2") == 0);
    execute(db, "INSERT INTO t VALUES (1,111,NULL,FALSE)");
    execute(db, "ROLLBACK");
    scalar(db, "SELECT n FROM t WHERE id=1", DB_INTEGER, 45);
    close_db(db);
}

/* NOTIFY and pg_notify (notify.c): what db_notification_take gives, as
 * "channel:payload@pid " each, the handle's own pid shown as 0. */
static void take_notifications(db_t *db, char *out, size_t size)
{
    const char *channel, *payload;
    const void *session;
    char item[200];
    long pid;
    out[0] = '\0';
    while (db_notification_take(db, &channel, &payload, &pid, &session)) {
        sprintf(item, "%.60s:%.60s@%ld ", channel, payload, session ? pid : 0L);
        if (strlen(out) + strlen(item) < size) strcat(out, item);
    }
}

/* Nothing kept without a consumer; with one, commits send in commit
 * order, a rollback, a rolled back savepoint and a failed statement drop,
 * a transaction's repeats come once, each session's wait for its own
 * transaction, functions' and triggers' ride their statement; and an
 * allocation failure fails the NOTIFY alone. */
static void test_notifications(void)
{
    db_t *db;
    db_session_t *other;
    db_stmt_t *stmt;
    const db_batch_t *batch;
    db_config_t config;
    fault_allocator_t fault;
    db_status_t status;
    char got[1024];
    size_t nth;
    int sent;
    db = open_db(NULL);
    execute(db, "NOTIFY quiet, 'nobody takes it'");
    CHECK(!db_notification_ready(db));
    expect_error(db, "SELECT pg_notify('', 'x')", DB_RANGE);
    expect_error(db, "SELECT pg_notify(repeat('c', 64), 'x')", DB_RANGE);
    expect_error(db, "SELECT pg_notify('c', repeat('x', 8000))", DB_RANGE);
    db_notify_consumer(db, 1);
    execute(db, "NOTIFY jobs, 'one'");
    execute(db, "SELECT pg_notify('jobs', 'two')");
    CHECK(db_notification_ready(db));
    take_notifications(db, got, sizeof(got));
    CHECK(!strcmp(got, "jobs:one@0 jobs:two@0 "));
    execute(db, "BEGIN");
    execute(db, "NOTIFY jobs, 'a'");
    execute(db, "NOTIFY Jobs, 'a'");
    execute(db, "SELECT pg_notify('jobs', 'a'), pg_notify('other', 'a'), pg_notify('jobs', NULL)");
    execute(db, "SAVEPOINT s");
    execute(db, "NOTIFY jobs, 'undone'");
    execute(db, "ROLLBACK TO SAVEPOINT s");
    expect_error(db, "SELECT pg_notify('jobs', 'failed'), 1 / 0", DB_RANGE);
    CHECK(!db_notification_ready(db));
    execute(db, "COMMIT");
    take_notifications(db, got, sizeof(got));
    CHECK(!strcmp(got, "jobs:a@0 other:a@0 jobs:@0 "));
    execute(db, "BEGIN");
    execute(db, "NOTIFY jobs, 'gone'");
    execute(db, "ROLLBACK");
    expect_error(db, "SELECT pg_notify('jobs', 'failed'), 1 / 0", DB_RANGE);
    CHECK(!db_notification_ready(db));
    /* Functions and triggers: their statement's. */
    execute(db, "CREATE TABLE t (id INTEGER)");
    execute(db, "CREATE FUNCTION tell() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                "PERFORM pg_notify('rows', 'row ' || NEW.id); RETURN NEW; END $$");
    execute(db, "CREATE TRIGGER t_tell AFTER INSERT ON t FOR EACH ROW EXECUTE FUNCTION tell()");
    execute(db, "CREATE FUNCTION ping(n INTEGER) RETURNS INTEGER BEGIN NOTIFY pings; RETURN n; END");
    CHECK(execute(db, "INSERT INTO t VALUES (1), (2), (1)") == 3);
    take_notifications(db, got, sizeof(got));
    CHECK(!strcmp(got, "rows:row 1@0 rows:row 2@0 "));
    stmt = prepare(db, "SELECT ping(id) FROM t");
    CHECK(db_execute(stmt) == DB_OK);
    while ((status = db_next(stmt, &batch)) == DB_ROW) continue;
    CHECK(status == DB_DONE);
    db_finalize(stmt);
    take_notifications(db, got, sizeof(got));
    CHECK(!strcmp(got, "pings:@0 "));
    /* Sessions: each waits for its own transaction; commit order counts. */
    CHECK(db_session_new(db, &other) == DB_OK);
    CHECK(db_session_set_pid(other, 4242) == DB_OK);
    execute(db, "BEGIN");
    execute(db, "NOTIFY jobs, 'handle'");
    CHECK(db_session_use(db, other) == DB_OK);
    execute(db, "BEGIN");
    execute(db, "NOTIFY jobs, 'other'");
    execute(db, "COMMIT");
    CHECK(db_session_use(db, NULL) == DB_OK);
    execute(db, "COMMIT");
    take_notifications(db, got, sizeof(got));
    CHECK(!strcmp(got, "jobs:other@4242 jobs:handle@0 "));
    CHECK(db_session_use(db, other) == DB_OK);
    execute(db, "BEGIN");
    execute(db, "NOTIFY jobs, 'never'");
    CHECK(db_session_use(db, NULL) == DB_OK);
    CHECK(db_session_free(db, other) == DB_OK);
    CHECK(!db_notification_ready(db));
    /* PREPARE TRANSACTION refuses a transaction with notifications. */
    db_set_max_prepared_transactions(db, 2);
    execute(db, "BEGIN");
    execute(db, "NOTIFY jobs, 'held'");
    expect_error(db, "PREPARE TRANSACTION 'n'", DB_STATE);
    execute(db, "ROLLBACK");
    CHECK(!db_notification_ready(db));
    close_db(db);
    /* Allocation failures: the NOTIFY fails, and nothing half made stays. */
    sent = 0;
    for (nth = 1; nth < 40; nth++) {
        memset(&fault, 0, sizeof(fault));
        db_config_init(&config);
        config.allocate = fault_allocate; config.release = fault_release;
        config.allocator_user = &fault;
        db = open_db(&config);
        db_notify_consumer(db, 1);
        execute(db, "BEGIN");
        stmt = prepare(db, "NOTIFY jobs, 'maybe'");
        fault.calls = 0; fault.fail_at = nth;
        status = db_execute(stmt);
        fault.fail_at = 0;
        db_finalize(stmt);
        CHECK(status == DB_OK || status == DB_NOMEM);
        execute(db, "COMMIT");
        take_notifications(db, got, sizeof(got));
        CHECK(!strcmp(got, status == DB_OK ? "jobs:maybe@0 " : ""));
        sent += status == DB_OK;
        close_db(db);
        CHECK(fault.blocks == 0);
    }
    CHECK(sent > 0);
}

static void test_write_allocation_failures(void)
{
    fault_allocator_t fault;
    db_config_t config;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t nth, failures;
    int phase;
    failures = 0;
    for (phase = 0; phase < 5; phase++) {
        for (nth = 1; nth < 200; nth++) {
            memset(&fault, 0, sizeof(fault)); db_config_init(&config);
            config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
            db = open_db(&config);
            execute(db, "CREATE TABLE t(id INT PRIMARY KEY, s TEXT)");
            execute(db, "INSERT INTO t VALUES (1,'one'),(2,'two'),(3,'three')");
            execute(db, "BEGIN");
            s = prepare(db, phase == 0 ? "UPDATE t SET id=4-id, s=s" :
                            phase == 1 ? "DELETE FROM t" : phase == 2 ? "SAVEPOINT point" :
                            phase == 3 ? "INSERT INTO t SELECT id+2,TRIM(s) FROM t ORDER BY id ON CONFLICT DO NOTHING" :
                            "INSERT INTO t VALUES (1,'changed'),(4,'new'),(4,'again'),(5,'last') "
                            "ON CONFLICT(id) DO UPDATE SET id=id+10,s=TRIM(excluded.s) WHERE id<10");
            fault.calls = 0; fault.fail_at = nth;
            status = db_execute(s); fault.fail_at = 0;
            CHECK(status == DB_OK || status == DB_NOMEM);
            db_finalize(s);
            if (status == DB_NOMEM)
                CHECK(row_count(db, "SELECT * FROM t WHERE id=1 AND s='one'") == 1);
            if (phase >= 3)
                CHECK(row_count(db, "SELECT * FROM t") == (status == DB_OK ? 5 : 3));
            execute(db, "ROLLBACK");
            CHECK(row_count(db, "SELECT * FROM t") == 3);
            CHECK(row_count(db, "SELECT * FROM t WHERE id=3 AND s='three'") == 1);
            close_db(db); CHECK(fault.blocks == 0 && fault.bytes == 0);
            if (status == DB_OK) break;
            failures++;
        }
        CHECK(nth < 200);
    }
    printf("transactional statement allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_live_index_allocations(void)
{
    char dir[] = "live-index-alloc-XXXXXX";
    char path[80];
    fault_allocator_t fault;
    db_config_t config;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    db_live_index_stats_t live;
    db_page_scan_stats_t stats;
    const db_batch_t *batch;
    db_integer_hit_t hits[6];
    long keys[6] = {8, 2, 1, -3, -3, 10};
    size_t nth, calls, failures;
    CHECK(mkdtemp(dir) != NULL);
    memset(&fault, 0, sizeof(fault)); db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    CHECK(db_open_live(NULL, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE t(k INT PRIMARY KEY, v INT)");
    execute(db, "INSERT INTO t VALUES (1,5),(2,6),(3,7),(8,NULL)");
    execute(db, "DELETE FROM t WHERE k=1");
    CHECK(db_vacuum_indexed(db) == DB_OK);
    execute(db, "UPDATE t SET k=-3 WHERE k=3");
    execute(db, "DELETE FROM t WHERE k=2");
    execute(db, "INSERT INTO t VALUES (10,9)");
    close_db(db);
    failures = 0;
    for (nth = 1; nth < 500; nth++) {
        fault.calls = 0; fault.fail_at = nth;
        status = db_rebuild_live_index(&config, dir);
        CHECK(!fault.blocks && !fault.bytes);
        if (status == DB_OK && fault.calls < nth) break;
        CHECK(status == DB_NOMEM || status == DB_OK);
        if (status != DB_OK) failures++;
    }
    CHECK(nth < 500);
    /* A failed optional sidecar allocation may recover by ordinary replay.
     * Keep injecting up to the total of an uninterrupted indexed open. */
    fault.fail_at = fault.calls = 0;
    CHECK(db_open_live_reader(&config, dir, &db) == DB_OK);
    CHECK(db_live_index_stats(db, &live) && live.changed_slots == 3);
    calls = fault.calls;
    close_db(db);
    for (nth = 1; nth <= calls; nth++) {
        fault.calls = 0; fault.fail_at = nth;
        status = db_open_live_reader(&config, dir, &db);
        fault.fail_at = 0;
        if (status == DB_OK) {
            diagnostic_db = db;
            CHECK(row_count(db, "SELECT k FROM t ORDER BY k LIMIT 4") == 3);
            close_db(db);
        } else {
            CHECK(status == DB_NOMEM && !db);
            failures++;
        }
        CHECK(!fault.blocks && !fault.bytes);
    }
    CHECK(db_open_live_reader(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    s = prepare(db, "SELECT v FROM t WHERE k=?");
    for (nth = 1; nth < 300; nth++) {
        fault.calls = 0; fault.fail_at = nth;
        status = db_lookup_integers(s, keys, 6, hits);
        fault.fail_at = 0;
        if (status == DB_OK) break;
        CHECK(status == DB_NOMEM);
        failures++;
    }
    CHECK(nth < 300);
    CHECK(hits[0].found && !hits[0].valid && !hits[1].found && !hits[2].found);
    CHECK(hits[3].valid && hits[3].value == 7 && hits[4].value == 7 && hits[5].value == 9);
    db_page_scan_stats(s, &stats);
    CHECK(stats.base_rows == 3 && stats.page_reads > 0);
    CHECK(db_next(s, &batch) == DB_DONE);
    CHECK(db_execute(s) == DB_OK && db_lookup_integers(s, keys, 6, hits) == DB_BUSY);
    CHECK(db_next(s, &batch) == DB_ROW && batch->columns[0].integers[0] == 9);
    CHECK(db_next(s, &batch) == DB_DONE);
    db_finalize(s);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.idx", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.instance", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("live index rebuild, reopen and bulk allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_paged_write_allocations(int secondary)
{
    static const char *statements[] = {
        "UPDATE t SET k=3-k,v=v||'z' WHERE k IN (1,2)",
        "INSERT INTO t VALUES (4,'q'),(5,'r'),(6,'s'),(7,'x'),(8,'y')",
        "DELETE FROM t WHERE k IN (2,3)"
    };
    static const char *indexed[] = {
        "UPDATE x SET u=3-u,b=7,v=v+10 WHERE k IN (1,2)",
        "INSERT INTO x VALUES (4,1,4,104),(5,1,5,105),(6,2,6,106)",
        "DELETE FROM x WHERE b=1",
        "SELECT k FROM x WHERE b=1 ORDER BY ROW_ID()"
    };
    const db_batch_t *batch;
    char dir[] = "live-writer-alloc-XXXXXX";
    char path[80];
    fault_allocator_t fault;
    db_config_t config;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    db_paged_write_stats_t stats;
    size_t nth, failures, i, prior, n, j, rows, calls;
    CHECK(mkdtemp(dir) != NULL);
    memset(&fault, 0, sizeof(fault)); db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    CHECK(db_open_live(NULL, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE t(k INT PRIMARY KEY, v TEXT)");
    execute(db, "INSERT INTO t VALUES (1,'a'),(2,'b')");
    if (secondary) {
        execute(db, "SET paged_secondary=on");
        execute(db, "CREATE TABLE x(k INT PRIMARY KEY,b INT,u INT UNIQUE,v INT UNIQUE)");
        execute(db, "CREATE INDEX bx ON x(b)");
        execute(db, "INSERT INTO x VALUES (1,1,1,101),(2,2,2,102)");
    }
    CHECK(db_vacuum_indexed(db) == DB_OK);
    close_db(db);
    failures = 0;
    n = secondary ? sizeof(indexed)/sizeof(indexed[0]) : sizeof(statements)/sizeof(statements[0]);
    for (i = 0; i < 2 * n; i++) {
        j = i % n;
        for (nth = 1; nth < 300; nth++) {
            CHECK(db_open_paged_writer(&config, dir, &db) == DB_OK);
            diagnostic_db = db;
            if (i >= n) CHECK(db_set_paged_write_memory(db, 0) == DB_OK);
            execute(db, "BEGIN");
            if (secondary) {
                execute(db, "SET paged_secondary=on");
                execute(db, "UPDATE x SET b=1 WHERE k=2");
                execute(db, "INSERT INTO x VALUES (3,1,3,103)");
            } else if (j != 1) {
                execute(db, "UPDATE t SET v='b' WHERE k=2");
                execute(db, "INSERT INTO t VALUES (3,'c')");
            }
            execute(db, "SAVEPOINT a");
            CHECK(db_paged_write_stats(db, &stats));
            prior = stats.pending_bytes;
            s = prepare(db, secondary ? indexed[j] : statements[j]);
            fault.calls = 0; fault.fail_at = nth;
            status = db_execute(s);
            if (secondary && j == 3 && status == DB_OK) {
                rows = 0;
                while ((status = db_next(s, &batch)) == DB_ROW) rows += batch->row_count;
                if (status == DB_DONE) { CHECK(rows == 3); status = DB_OK; }
            }
            calls = fault.calls;
            fault.fail_at = 0;
            db_finalize(s);
            if (status == DB_OK) execute(db, "ROLLBACK TO a");
            else { CHECK(status == DB_NOMEM); failures++; }
            CHECK(db_paged_write_stats(db, &stats) && stats.pending_bytes == prior);
            if (secondary) {
                CHECK(row_count(db, "SELECT k FROM x WHERE b=1 ORDER BY ROW_ID()") == 3);
                CHECK(row_count(db, "SELECT k FROM x WHERE u=1 AND k=1") == 1);
                CHECK(row_count(db, "SELECT k FROM x WHERE u=2 AND k=2") == 1);
                CHECK(row_count(db, "SELECT k FROM x WHERE u=4") == 0);
                CHECK(row_count(db, "SELECT k FROM x WHERE v=101 AND k=1") == 1);
            } else {
                CHECK(row_count(db, "SELECT k FROM t WHERE k=1 AND v='a'") == 1);
                CHECK(row_count(db, "SELECT k FROM t WHERE k=2 AND v='b'") == 1);
                CHECK(row_count(db, "SELECT k FROM t WHERE k=3 AND v='c'") == (size_t)(j != 1));
                CHECK(row_count(db, "SELECT k FROM t ORDER BY k LIMIT 8") == (size_t)(j == 1 ? 2 : 3));
            }
            execute(db, "ROLLBACK");
            close_db(db);
            CHECK(!fault.blocks && !fault.bytes);
            if (status == DB_OK && nth > calls) break;
        }
        CHECK(nth < 300);
    }
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.idx", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.instance", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("%s allocation failures checked: %lu\n", secondary ? "paged secondary" : "paged write", (unsigned long)failures);
}

static void test_live_allocations(void)
{
    char dir[] = "live-alloc-XXXXXX";
    char path[80];
    fault_allocator_t fault;
    db_config_t config;
    db_t *db, *second;
    db_stmt_t *commit;
    db_status_t status;
    size_t nth, failures;
    CHECK(mkdtemp(dir) != NULL);
    memset(&fault, 0, sizeof(fault)); db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_open_live(NULL, dir, &second) == DB_BUSY && second == NULL);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, s TEXT)");
    execute(db, "BEGIN");
    execute(db, "INSERT INTO t VALUES (1,'one'),(2,'two'),(3,'three')");
    execute(db, "UPDATE t SET s='three!' WHERE id=3");
    execute(db, "DELETE FROM t WHERE id=1");
    commit = prepare(db, "COMMIT");
    for (nth = 1; nth < 300; nth++) {
        fault.calls = 0; fault.fail_at = nth;
        status = db_execute(commit); fault.fail_at = 0;
        if (status == DB_OK) break;
        CHECK(status == DB_NOMEM && db_in_transaction(db));
        CHECK(row_count(db, "SELECT * FROM t") == 2);
    }
    CHECK(nth < 300); failures = nth - 1;
    db_finalize(commit); close_db(db);
    CHECK(fault.blocks == 0 && fault.bytes == 0);
    for (nth = 1; nth < 300; nth++) {
        fault.calls = 0; fault.fail_at = nth;
        status = db_open_live(&config, dir, &db); fault.fail_at = 0;
        if (status == DB_OK) break;
        CHECK(status == DB_NOMEM && db == NULL && fault.blocks == 0 && fault.bytes == 0);
    }
    CHECK(nth < 300); failures += nth - 1;
    diagnostic_db = db;
    CHECK(row_count(db, "SELECT * FROM t WHERE id=3 AND s='three!'") == 1);
    CHECK(row_count(db, "SELECT * FROM t") == 2);
    close_db(db); CHECK(fault.blocks == 0 && fault.bytes == 0);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("live commit/reopen allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_limits(void)
{
    db_config_t config;
    db_t *db;
    db_stmt_t *stmt;
    db_memory_stats_t stats;
    db_status_t status;
    size_t i;
    size_t inserted;
    db_config_init(&config); config.max_sql_bytes = 12;
    db = open_db(&config);
    expect_error(db, "SELECT 1234567", DB_LIMIT);
    close_db(db);
    db_config_init(&config); config.max_expression_nodes = 3;
    db = open_db(&config);
    scalar(db, "SELECT 1+2", DB_INTEGER, 3);
    expect_error(db, "SELECT 1+2+3", DB_LIMIT);
    close_db(db);
    db_config_init(&config); config.max_expression_depth = 4;
    db = open_db(&config);
    expect_error(db, "SELECT (((((1)))))", DB_LIMIT);
    expect_error(db, "SELECT 1+2+3+4+5+6", DB_LIMIT);
    close_db(db);
    db_config_init(&config); config.memory_limit = 32768; config.batch_rows = 2;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, label TEXT)");
    stmt = prepare(db, "INSERT INTO t VALUES (?, 'memory budget test payload')");
    inserted = 0;
    for (i = 0; i < 1000; i++) {
        CHECK(db_bind_integer(stmt, 1, (long)i) == DB_OK);
        status = db_execute(stmt);
        if (status != DB_OK) break;
        inserted++;
    }
    CHECK(status == DB_LIMIT && inserted != 0);
    CHECK(db_changes(stmt) == 0);
    db_finalize(stmt);
    db_memory_stats(db, &stats);
    CHECK(stats.peak <= config.memory_limit);
    CHECK(row_count(db, "SELECT id FROM t") == inserted);
    close_db(db);
}

static void test_parser_mutations(void)
{
    static const char *seeds[] = {
        "SELECT 1+2*3 WHERE NOT FALSE", "SELECT 'it''s' AS \"a\"\"b\"",
        "SELECT ?, NULL, TRUE, -2147483648", "SELECT * FROM t WHERE id = 1",
        "INSERT INTO t VALUES (1,'one'),(2,'two')",
        "CREATE TABLE x(id INTEGER PRIMARY KEY, s TEXT NOT NULL)",
        "SELECT (1 + (2 * 3)) / 0 /* tail */", "EXPLAIN SELECT id FROM t WHERE id = ?",
        "SELECT x.*,y.s FROM t x LEFT JOIN t y ON y.id=x.id ORDER BY x.id LIMIT 2",
        "SELECT s,COUNT(DISTINCT id) FROM t GROUP BY s HAVING COUNT(*)>1 ORDER BY 2 DESC",
        "SELECT DISTINCT s FROM t ORDER BY 1 NULLS LAST"
    };
    static const char alphabet[] = "'\"?;()+-*/=<>!_, abcdef0123456789\n\t";
    db_t *db;
    db_stmt_t *stmt;
    db_memory_stats_t before;
    db_memory_stats_t after;
    db_status_t status;
    char sql[256];
    size_t i;
    size_t j;
    size_t length;
    unsigned long random;
    db = open_db(NULL);
    execute(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, s TEXT)");
    db_memory_stats(db, &before);
    random = 20261207UL;
    for (i = 0; i < 5000; i++) {
        strcpy(sql, seeds[i % (sizeof(seeds) / sizeof(seeds[0]))]);
        length = strlen(sql);
        for (j = 0; j < 1 + i % 4; j++) {
            random = (random * 1664525UL + 1013904223UL) & 0xffffffffUL;
            sql[random % length] = alphabet[(random >> 8) % (sizeof(alphabet) - 1)];
        }
        if (i % 5 == 0) sql[random % length] = '\0';
        status = db_prepare(db, sql, &stmt);
        if (status == DB_OK) db_finalize(stmt);
        else CHECK(stmt == NULL);
        db_memory_stats(db, &after);
        CHECK(before.used == after.used);
    }
    close_db(db);
    puts("parser mutations checked: 5000 (seed 20261207)");
}

static void test_result_reuse(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *stmt;
    const db_batch_t *batch;
    db_memory_stats_t before;
    db_memory_stats_t after;
    size_t i;
    size_t calls;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config); config.batch_rows = 2;
    config.allocate = fault_allocate; config.release = fault_release;
    config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE reuse(id INTEGER PRIMARY KEY, s TEXT)");
    execute(db, "INSERT INTO reuse VALUES (1,'one'),(2,'two')");
    stmt = prepare(db, "SELECT id,s FROM reuse WHERE id = ?");
    CHECK(db_bind_integer(stmt, 1, 1) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(db_next(stmt, &batch) == DB_DONE);
    calls = fault.calls;
    for (i = 0; i < 1000; i++) {
        CHECK(db_bind_integer(stmt, 1, (long)(1 + i % 2)) == DB_OK);
        CHECK(db_execute(stmt) == DB_OK);
        CHECK(db_next(stmt, &batch) == DB_ROW && batch->row_count == 1);
        CHECK(batch->columns[0].integers[0] == (long)(1 + i % 2));
        CHECK(memcmp(batch->columns[1].texts[0].data, i % 2 ? "two" : "one", 3) == 0);
        CHECK(db_next(stmt, &batch) == DB_DONE);
    }
    CHECK(fault.calls == calls); /* No allocation in the repeated read path. */
    for (i = 0; i < 100; i++) { /* Nor with a reset between runs: small vectors stay. */
        db_reset(stmt);
        CHECK(db_bind_integer(stmt, 1, (long)(1 + i % 2)) == DB_OK);
        CHECK(db_execute(stmt) == DB_OK);
        CHECK(db_next(stmt, &batch) == DB_ROW && batch->row_count == 1);
        CHECK(batch->columns[0].integers[0] == (long)(1 + i % 2));
        CHECK(db_next(stmt, &batch) == DB_DONE);
    }
    CHECK(fault.calls == calls);
    db_memory_stats(db, &before);
    db_reset(stmt);
    db_memory_stats(db, &after);
    CHECK(after.used == before.used);
    db_finalize(stmt);
    stmt = prepare(db, "SELECT ?");
    CHECK(db_bind_integer(stmt, 1, 17) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->columns[0].integers[0] == 17);
    /* Restart while running also releases the old read guard. */
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(db_next(stmt, &batch) == DB_DONE);
    CHECK(db_bind_null(stmt, 1) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->columns[0].type == DB_NULL && !batch->columns[0].valid[0]);
    CHECK(batch->columns[0].integers == NULL && batch->columns[0].texts == NULL);
    CHECK(db_next(stmt, &batch) == DB_DONE);
    CHECK(db_bind_text(stmt, 1, "a\0b", 3) == DB_OK);
    fault.fail_at = fault.calls + 1; /* Type-changing result allocation fails. */
    CHECK(db_execute(stmt) == DB_NOMEM);
    fault.fail_at = 0;
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->columns[0].type == DB_TEXT && batch->columns[0].integers == NULL);
    CHECK(batch->columns[0].texts[0].size == 3);
    CHECK(memcmp(batch->columns[0].texts[0].data, "a\0b", 3) == 0);
    CHECK(db_next(stmt, &batch) == DB_DONE);
    CHECK(db_bind_boolean(stmt, 1, 1) == DB_OK);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW);
    CHECK(batch->columns[0].type == DB_BOOLEAN && batch->columns[0].texts == NULL);
    CHECK(batch->columns[0].integers[0] == 1);
    db_finalize(stmt);
    execute(db, "INSERT INTO reuse VALUES (3,'three')"); /* No leaked cursor guard. */
    close_db(db);
    CHECK(fault.blocks == 0 && fault.bytes == 0);
    /* A reset releases result vectors past 64 KiB: four text columns of 4,096 rows. */
    db_config_init(&config); config.batch_rows = 4096;
    db = open_db(&config);
    execute(db, "CREATE TABLE wide(id INTEGER PRIMARY KEY, s TEXT)");
    execute(db, "INSERT INTO wide VALUES (1,'one'),(2,'two')");
    stmt = prepare(db, "SELECT s, s, s, s FROM wide");
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW && batch->row_count == 2);
    db_memory_stats(db, &before);
    db_reset(stmt);
    db_memory_stats(db, &after);
    CHECK(after.used + 4 * 4096 * sizeof(db_text_t) <= before.used);
    CHECK(db_execute(stmt) == DB_OK);
    CHECK(db_next(stmt, &batch) == DB_ROW && batch->row_count == 2);
    CHECK(memcmp(batch->columns[3].texts[1].data, "two", 3) == 0);
    db_finalize(stmt);
    close_db(db);
    puts("prepared-read reuse: 1000 executions, zero allocation calls after warmup");
}

static void test_relational_cursors(void)
{
    db_t *db;
    db_config_t config;
    db_stmt_t *s, *write;
    const db_batch_t *batch;
    db_config_init(&config);
    config.batch_rows = 1;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, s TEXT, n INT)");
    execute(db, "INSERT INTO t VALUES (1,'one',2),(2,'two',3),(3,NULL,NULL)");
    s = prepare(db, "SELECT x.*, y.s FROM t x LEFT JOIN t y ON y.id=x.n "
                    "ORDER BY x.id DESC LIMIT 2 OFFSET 1");
    CHECK(strstr(db_explain(s), "LEFT JOIN USING INTEGER PRIMARY KEY") != NULL);
    CHECK(strstr(db_explain(s), "TOP-N") != NULL);
    CHECK(db_column_count(s) == 4 && strcmp(db_column_name(s, 1), "s") == 0);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->columns[0].integers[0] == 2 && !batch->columns[3].valid[0]);
    write = prepare(db, "UPDATE t SET s=s");
    CHECK(db_execute(write) == DB_BUSY);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->columns[0].integers[0] == 2);
    db_cancel(s);
    CHECK(db_next(s, &batch) == DB_CANCELLED && batch == NULL);
    CHECK(db_execute(write) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(db_next(s, &batch) == DB_ROW && batch->columns[0].integers[0] == 1);
    CHECK(db_next(s, &batch) == DB_DONE);
    db_finalize(s);
    db_finalize(write);

    s = prepare(db, "SELECT MIN(?),COUNT(?) FROM t HAVING ?");
    CHECK(db_execute(s) == DB_STATE);
    CHECK(db_bind_integer(s, 1, 7) == DB_OK && db_bind_null(s, 2) == DB_OK);
    CHECK(db_bind_integer(s, 3, 1) == DB_OK && db_execute(s) == DB_TYPE);
    CHECK(db_bind_boolean(s, 3, 1) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &batch) == DB_ROW && batch->columns[0].integers[0] == 7);
    CHECK(batch->columns[1].integers[0] == 0 && db_next(s, &batch) == DB_DONE);
    CHECK(db_bind_text(s, 1, "x\0z", 3) == DB_OK && db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->columns[0].type == DB_TEXT && batch->columns[0].texts[0].size == 3);
    CHECK(memcmp(batch->columns[0].texts[0].data, "x\0z", 3) == 0);
    CHECK(batch->columns[1].integers[0] == 3);
    db_finalize(s);

    s = prepare(db, "SELECT ? AS k, COUNT(*) FILTER (WHERE ?) FROM t GROUP BY 1");
    CHECK(db_bind_text(s, 1, "k\0x", 3) == DB_OK);
    CHECK(db_bind_integer(s, 2, 1) == DB_OK && db_execute(s) == DB_TYPE);
    CHECK(db_bind_null(s, 2) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &batch) == DB_ROW && batch->columns[0].type == DB_TEXT);
    CHECK(batch->columns[0].texts[0].size == 3 && batch->columns[1].integers[0] == 0);
    CHECK(db_next(s, &batch) == DB_DONE);
    CHECK(db_bind_integer(s, 1, 42) == DB_OK && db_bind_boolean(s, 2, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->columns[0].type == DB_INTEGER && batch->columns[0].integers[0] == 42);
    CHECK(batch->columns[1].integers[0] == 3);
    db_finalize(s);
    scalar(db, "SELECT COUNT(*) filter FROM t ORDER BY filter", DB_BIGINT, 3);
    scalar(db, "SELECT COUNT(*) FILTER (WHERE n IS NOT NULL) FROM t", DB_BIGINT, 2);
    scalar(db, "SELECT SUM(1/0) FILTER (WHERE FALSE) FROM t", DB_NULL, 0);
    expect_error(db, "SELECT n, COUNT(*) FROM t GROUP BY n+1", DB_TYPE);
    CHECK(row_count(db, "SELECT n AS id, COUNT(*) FROM t GROUP BY id") == 3);
    expect_error(db, "SELECT COUNT(*) AS n FROM t GROUP BY 1", DB_TYPE);
    expect_error(db, "SELECT COUNT(*) FROM t GROUP BY 0", DB_RANGE);
    expect_error(db, "SELECT COUNT(*) FROM t GROUP BY 2", DB_RANGE);
    expect_error(db, "SELECT n AS x,id AS x FROM t GROUP BY x", DB_TYPE);
    expect_error(db, "SELECT COUNT(*) FROM t GROUP BY missing", DB_NOT_FOUND);
    expect_error(db, "SELECT COUNT(*) FILTER (WHERE COUNT(*)>0) FROM t", DB_TYPE);
    expect_error(db, "SELECT COUNT(*) FILTER (WHERE n) FROM t", DB_TYPE);
    expect_error(db, "SELECT COUNT(*) FROM t GROUP BY 1/(id-id)", DB_RANGE);
    expect_error(db, "SELECT id FROM t a JOIN t b ON a.id=b.id", DB_TYPE);
    expect_error(db, "SELECT t.s FROM t AS x", DB_NOT_FOUND);
    expect_error(db, "SELECT x.* FROM t", DB_NOT_FOUND);
    expect_error(db, "SELECT * FROM t x JOIN t x ON TRUE", DB_TYPE);
    expect_error(db, "SELECT * FROM t x JOIN t y ON z.id=y.id JOIN t z ON TRUE", DB_NOT_FOUND);
    expect_error(db, "SELECT * FROM t x LEFT JOIN t y ON y.id", DB_TYPE);
    CHECK(row_count(db, "SELECT * FROM t RIGHT JOIN t y ON TRUE") ==
          row_count(db, "SELECT * FROM t CROSS JOIN t y"));
    CHECK(row_count(db, "SELECT * FROM t FULL JOIN t y ON TRUE") ==
          row_count(db, "SELECT * FROM t CROSS JOIN t y"));
    expect_error(db, "SELECT sum(s) FROM t", DB_TYPE);
    /* A sum past INTEGER's range is the BIGINT it is declared. */
    scalar(db, "SELECT sum(2147483647) - 2147483647 * count(*) FROM t", DB_BIGINT, 0);
    expect_error(db, "SELECT min(count(*)) FROM t", DB_TYPE);
    expect_error(db, "SELECT count(DISTINCT *) FROM t", DB_SYNTAX);
    expect_error(db, "SELECT sum(DISTINCT s) FROM t", DB_TYPE);
    expect_error(db, "SELECT n, count(*) FROM t", DB_TYPE);
    expect_error(db, "SELECT count(*) FROM t ORDER BY s", DB_TYPE);
    scalar(db, "SELECT count(*) FROM t GROUP BY id HAVING s IS NULL", DB_BIGINT, 1);
    expect_error(db, "SELECT id FROM t WHERE count(*)>1", DB_TYPE);
    expect_error(db, "UPDATE t SET n=count(*)", DB_TYPE);
    expect_error(db, "SELECT DISTINCT s FROM t ORDER BY n", DB_TYPE);
    expect_error(db, "SELECT id AS x,n AS x FROM t ORDER BY x", DB_TYPE);
    expect_error(db, "SELECT s FROM t ORDER BY 2", DB_RANGE);
    expect_error(db, "SELECT s FROM t ORDER BY 0", DB_RANGE);
    scalar(db, "SELECT COUNT(*) FROM t WHERE id=99", DB_BIGINT, 0);
    scalar(db, "SELECT SUM(n) FROM t WHERE id=99", DB_NULL, 0);
    CHECK(row_count(db, "EXPLAIN SELECT SUM(?) FROM t HAVING ? ORDER BY 1") == 1);
    s = prepare(db, "SELECT count(*) FROM t a JOIN t b ON ?");
    CHECK(db_bind_integer(s, 1, 1) == DB_OK && db_execute(s) == DB_TYPE);
    db_finalize(s);
    s = prepare(db, "SELECT SUM(?) FROM t");
    CHECK(db_bind_text(s, 1, "1", 1) == DB_OK && db_execute(s) == DB_TYPE);
    db_finalize(s);
    execute(db, "BEGIN");
    execute(db, "CREATE TABLE z(id INT PRIMARY KEY)");
    s = prepare(db, "SELECT a.id FROM t a CROSS JOIN t b LEFT JOIN z ON z.id=b.id");
    execute(db, "ROLLBACK");
    execute(db, "CREATE TABLE z(id INT PRIMARY KEY)");
    CHECK(db_execute(s) == DB_STATE);
    db_finalize(s);
    close_db(db);
}

static void test_relational_allocations(void)
{
    const char *sql[] = {
        "SELECT a.*,b.id FROM t a LEFT JOIN t b ON b.id=a.id ORDER BY b.s,a.id LIMIT 3 OFFSET 2",
        "SELECT DISTINCT s,COUNT(*) AS n FROM t GROUP BY s,id HAVING SUM(id)>1 ORDER BY n,s",
        "SELECT COUNT(DISTINCT s),SUM(DISTINCT id),MIN(s) FROM t",
        "SELECT DISTINCT s FROM t LIMIT 2",
        "SELECT a.id,b.id FROM t a LEFT JOIN t b ON a.s=b.s ORDER BY a.id,b.id LIMIT 7",
        "SELECT DISTINCT COUNT(DISTINCT s),SUM(DISTINCT id) FROM t GROUP BY id ORDER BY 2 LIMIT 5",
        "SELECT id/7 AS k,COUNT(DISTINCT s) FILTER (WHERE id>3) FROM t GROUP BY k "
        "HAVING SUM(id) FILTER (WHERE id>1)>0 ORDER BY k DESC LIMIT 4",
        "SELECT CASE WHEN a.s IS NULL THEN b.s ELSE TRIM(a.s) END FROM t a FULL JOIN t b ON a.id=b.id",
        "SELECT a.id,b.id,c.s FROM t a FULL JOIN t b USING(s,id) LEFT JOIN t c USING(id,s)",
        "(SELECT s FROM t LIMIT 3) EXCEPT ALL (SELECT s FROM t LIMIT 1)",
        "SELECT s FROM t UNION SELECT 'other' ORDER BY 1",
        "WITH q AS (SELECT * FROM t LIMIT 3) SELECT * FROM q a JOIN (TABLE q) b USING(id)",
        "SELECT id,(SELECT s FROM t LIMIT 1) FROM t WHERE id IN (SELECT id FROM t LIMIT 3)",
        "SELECT DISTINCT id,s FROM t WHERE id<7 ORDER BY s FETCH FIRST ROW WITH TIES"
    };
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    size_t i, nth, before, failures;
    char insert[100];
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    config.batch_rows = 2;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, s TEXT)");
    for (i = 0; i < 40; i++) {
        sprintf(insert, "INSERT INTO t VALUES (%lu,'row')", (unsigned long)i);
        execute(db, insert);
    }
    failures = 0;
    for (i = 0; i < sizeof(sql)/sizeof(sql[0]); i++) {
        if (i + 1 == sizeof(sql)/sizeof(sql[0])) {
            db_set_sort_memory(db, 1);
            CHECK(db_set_temp_directory(db, ".") == DB_OK);
        }
        /* A first run builds what the database keeps, such as the
         * ordered key view of a key range. */
        CHECK(row_count(db, sql[i]) > 0);
        for (nth = 1; nth < 300; nth++) {
            before = fault.bytes;
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            if (status == DB_OK) {
                do { status = db_next(s, &batch); } while (status == DB_ROW);
            }
            fault.fail_at = 0;
            CHECK(status == DB_NOMEM || status == DB_DONE);
            /* A fallback that absorbed the failure leaves no error behind. */
            if (status == DB_DONE) CHECK(db_last_error(db)->code == DB_OK);
            if (s && status == DB_NOMEM) {
                CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
            }
            db_finalize(s);
            CHECK(before == fault.bytes);
            /* An optional probe allocation may fall back to a scan. Keep
             * injecting until the failure point lies past the last call. */
            if (status == DB_DONE && fault.calls < nth) break;
            failures++;
        }
        CHECK(nth < 300);
    }
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("relational query allocation failures checked: %lu\n", (unsigned long)failures);
}

/* Decoded page blocks: results stay exact while every allocation of key
 * lookups, ranges and repeated whole-table scans fails in turn, while the
 * cache is trimmed by a small limit and released for a query's memory. */
static long block_query(db_t *db, const char *sql, long key, db_status_t *status)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    long sum;
    size_t r, c;
    sum = 0;
    *status = db_prepare(db, sql, &s);
    if (*status != DB_OK) return 0;
    for (r = 1; *status == DB_OK && r <= db_parameter_count(s); r++)
        *status = db_bind_integer(s, r, key + 300 * (long)(r - 1));
    if (*status == DB_OK) *status = db_execute(s);
    while (*status == DB_OK || *status == DB_ROW) {
        *status = db_next(s, &batch);
        if (*status != DB_ROW) break;
        for (r = 0; r < batch->row_count; r++)
            for (c = 0; c < batch->column_count; c++) {
                const db_vector_t *v;
                v = &batch->columns[c];
                if (!v->valid[r]) sum += 7;
                else if (v->type == DB_INTEGER) sum += v->integers[r];
                else sum += (long)v->texts[r].size;
            }
    }
    db_finalize(s);
    return sum;
}

static void test_block_cache(void)
{
    static const char *const sql[] = {
        "SELECT v, s FROM b WHERE id = ?",
        "SELECT SUM(v), COUNT(s) FROM b WHERE id BETWEEN ? AND ?",
        "SELECT SUM(v), MAX(s) FROM b",
        "SELECT SUM(v), MAX(s) FROM b",
        "SELECT id FROM b WHERE id > ? ORDER BY v DESC, id LIMIT 5",
        "SELECT COUNT(*) FROM b x JOIN b y ON x.id = y.id WHERE x.id > ?",
        "SELECT SUM(k), MAX(t) FROM n",
        "SELECT SUM(k), MAX(t) FROM n WHERE k > ?",
        "SELECT SUM(v) FROM b",
        "SELECT COUNT(*) FROM b WHERE v > ?",
        "SELECT MAX(k) FROM n WHERE k < ?"
    };
    static const long keys[] = {5, 700, 1300, 260, 1999};
    const char *path = "block-cache-test.snap";
    long expected[sizeof(sql) / sizeof(sql[0])][5], got, sum;
    db_stmt_t *held, *other;
    const db_batch_t *batch;
    db_memory_stats_t memory;
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_status_t status;
    size_t i, k, nth, failures, limit;
    char insert[160];
    db = open_db(NULL);
    execute(db, "CREATE TABLE b(id INT PRIMARY KEY, v INT, s TEXT)");
    for (i = 1; i <= 2000; i += 100) {
        sprintf(insert, "INSERT INTO b SELECT value, value %% 31, REPEAT('x', value %% 23) "
                        "FROM generate_series(%lu, %lu)", (unsigned long)i, (unsigned long)i + 99);
        execute(db, insert);
    }
    /* A table without a primary key. */
    execute(db, "CREATE TABLE n(k INT, t TEXT)");
    execute(db, "INSERT INTO n SELECT value % 97, REPEAT('y', value % 5) FROM generate_series(1, 900)");
    CHECK(db_save_snapshot(db, path) == DB_OK);
    for (i = 0; i < sizeof(sql) / sizeof(sql[0]); i++)
        for (k = 0; k < 5; k++) {
            expected[i][k] = block_query(db, sql[i], keys[k], &status);
            CHECK(status == DB_DONE);
        }
    close_db(db);
    failures = 0;
    /* Generous, trimming and tight limits: every block cached, a few kept,
     * none worth keeping. Each pass repeats the queries on one reader. */
    for (limit = 0; limit < 3; limit++) {
        memset(&fault, 0, sizeof(fault));
        db_config_init(&config);
        config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
        if (limit == 1) config.memory_limit = 400000;
        if (limit == 2) config.memory_limit = 120000;
        CHECK(db_open_snapshot_reader(&config, path, &db) == DB_OK);
        for (nth = 1; nth < 2000; nth++) {
            size_t calls;
            calls = 0;
            for (i = 0; i < sizeof(sql) / sizeof(sql[0]); i++)
                for (k = 0; k < 5; k++) {
                    fault.calls = 0; fault.fail_at = nth;
                    got = block_query(db, sql[i], keys[k], &status);
                    calls += fault.calls;
                    fault.fail_at = 0;
                    CHECK(status == DB_DONE || status == DB_NOMEM);
                    if (status == DB_DONE) {
                        CHECK(got == expected[i][k]);
                        CHECK(db_last_error(db)->code == DB_OK);
                    } else failures++;
                }
            /* The same queries again without failures. */
            for (i = 0; i < sizeof(sql) / sizeof(sql[0]); i++)
                for (k = 0; k < 5; k++) {
                    got = block_query(db, sql[i], keys[k], &status);
                    CHECK(status == DB_DONE && got == expected[i][k]);
                }
            if (calls < nth) break;
            if (nth > 400) nth += nth / 8;
        }
        close_db(db);
        CHECK(!fault.blocks && !fault.bytes);
    }
    /* A cursor keeps its block while others load, trim and release blocks:
     * one row at a time, under a limit whose cache holds about three. */
    db_config_init(&config);
    config.batch_rows = 1;
    config.memory_limit = 600000;
    CHECK(db_open_snapshot_reader(&config, path, &db) == DB_OK);
    for (k = 0; k < 3; k++) {
        held = prepare(db, k == 1 ? "SELECT id, s FROM b WHERE id BETWEEN ? AND ? ORDER BY ROW_ID() DESC" :
                           "SELECT id, s FROM b WHERE id BETWEEN ? AND ?");
        CHECK(db_bind_integer(held, 1, 300) == DB_OK && db_bind_integer(held, 2, 500) == DB_OK);
        CHECK(db_execute(held) == DB_OK);
        sum = 0;
        for (i = 0; db_next(held, &batch) == DB_ROW; i++) {
            long id;
            id = batch->columns[0].integers[0];
            CHECK(id == (k == 1 ? 500 - (long)i : 300 + (long)i));
            CHECK(batch->columns[1].texts[0].size == (size_t)(id % 23));
            sum += id;
            if (i % 40 == 0) {
                /* Load, evict and release other blocks meanwhile. */
                size_t q;
                /* Blocks other than the held one, so it ages to the oldest. */
                for (q = 2; q < 8; q++) {
                    got = block_query(db, sql[0], (long)q * 256 + 7 + (long)i, &status);
                    CHECK(status == DB_DONE);
                }
                if (k == 2) {
                    /* Fits only after the cache gives its unpinned blocks back. */
                    got = block_query(db, "SELECT CHAR_LENGTH(REPEAT('x', 500000))", 0, &status);
                    CHECK(status == DB_DONE && got == 500000);
                }
            }
        }
        CHECK(i == 201 && sum == 201L * 400L);
        db_finalize(held);
    }
    /* Cursors left inside a block release it when they finish. */
    db_memory_stats(db, &memory);
    for (k = 0; k < 40; k++) {
        held = prepare(db, "SELECT id FROM b WHERE id BETWEEN ? AND ? LIMIT 1");
        CHECK(db_bind_integer(held, 1, (long)(k % 8) * 256 + 3) == DB_OK);
        CHECK(db_bind_integer(held, 2, (long)(k % 8) * 256 + 200) == DB_OK);
        CHECK(db_execute(held) == DB_OK && db_next(held, &batch) == DB_ROW);
        other = prepare(db, "SELECT COUNT(*) FROM b WHERE id > ?");
        CHECK(db_bind_integer(other, 1, (long)k) == DB_OK && db_execute(other) == DB_OK);
        CHECK(db_next(other, &batch) == DB_ROW);
        db_finalize(other);
        db_finalize(held);
    }
    {
        db_memory_stats_t after;
        db_memory_stats(db, &after);
        CHECK(after.used <= memory.used + config.memory_limit / 4);
    }
    close_db(db);
    /* A block that would exhaust the budget is decoded by the cursor
     * instead: hold most of the memory with an open result, then look up. */
    for (k = 0; k < 2; k++) {
        static size_t held_bytes;
        db_config_init(&config);
        config.batch_rows = 1;
        config.memory_limit = k ? held_bytes + 30000 : 1 << 24;
        CHECK(db_open_snapshot_reader(&config, path, &db) == DB_OK);
        db_set_sort_memory(db, 1 << 24);
        other = prepare(db, "SELECT v, s FROM b WHERE id = ?");
        held = prepare(db, "SELECT REPEAT('x', 200000)");
        CHECK(db_execute(held) == DB_OK && db_next(held, &batch) == DB_ROW);
        db_memory_stats(db, &memory);
        if (!k) held_bytes = memory.used;
        CHECK(db_bind_integer(other, 1, 777) == DB_OK && db_execute(other) == DB_OK);
        CHECK(db_next(other, &batch) == DB_ROW);
        CHECK(batch->columns[0].integers[0] == 777 % 31 && batch->columns[1].texts[0].size == 777 % 23);
        CHECK(db_next(other, &batch) == DB_DONE);
        db_finalize(other);
        db_finalize(held);
        close_db(db);
    }
    remove(path);
    printf("decoded block cache allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_bounded_ordering(void)
{
    db_config_t config;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *batch;
    size_t i;
    char sql[80];
    db_config_init(&config);
    config.memory_limit = 65536;
    config.batch_rows = 2;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT)");
    for (i = 0; i < 100; i++) {
        sprintf(sql, "INSERT INTO t VALUES (%lu)", (unsigned long)i);
        execute(db, sql);
    }
    db_set_sort_memory(db, 0);
    expect_error(db, "SELECT a.id,b.id FROM t a CROSS JOIN t b ORDER BY a.id DESC,b.id", DB_LIMIT);
    db_set_sort_memory(db, 2048);
    s = prepare(db, "SELECT a.id,b.id FROM t a CROSS JOIN t b ORDER BY a.id DESC,b.id");
    CHECK(db_execute(s) == DB_OK);
    for (i = 0; i < 10000; ) {
        size_t j;
        CHECK(db_next(s, &batch) == DB_ROW && batch->row_count > 0);
        for (j = 0; j < batch->row_count; j++, i++) {
            CHECK(batch->columns[0].integers[j] == (long)(99 - i / 100));
            CHECK(batch->columns[1].integers[j] == (long)(i % 100));
        }
    }
    CHECK(db_next(s, &batch) == DB_DONE);
    db_finalize(s);
    s = prepare(db, "SELECT a.id,b.id FROM t a CROSS JOIN t b ORDER BY a.id DESC,b.id LIMIT 3 OFFSET 1");
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW && batch->row_count == 2);
    CHECK(batch->columns[0].integers[0] == 99 && batch->columns[1].integers[0] == 1);
    CHECK(batch->columns[0].integers[1] == 99 && batch->columns[1].integers[1] == 2);
    CHECK(db_next(s, &batch) == DB_ROW && batch->row_count == 1 && batch->columns[1].integers[0] == 3);
    CHECK(db_next(s, &batch) == DB_DONE);
    db_finalize(s);
    close_db(db);
}

static void test_distinct_budget(void)
{
    db_t *db;
    db_config_t config;
    db_sort_stats_t stats;
    db_memory_stats_t memory;
    db_stmt_t *s;
    const db_batch_t *b;
    size_t i, j;
    char sql[64];
    db_config_init(&config); config.memory_limit = 65536; config.batch_rows = 5;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT)");
    for (i = 0; i < 80; i++) {
        sprintf(sql, "INSERT INTO t VALUES (%lu)", (unsigned long)i); execute(db, sql);
    }
    db_set_sort_memory(db, 0);
    expect_error(db, "SELECT DISTINCT a.id/2,b.id/2 FROM t a CROSS JOIN t b", DB_LIMIT);
    db_set_sort_memory(db, 512);
    s = prepare(db, "SELECT DISTINCT a.id/2,b.id/2 FROM t a CROSS JOIN t b ORDER BY 1 DESC,2");
    CHECK(strstr(db_explain(s), "SORT DISTINCT") != NULL);
    CHECK(db_execute(s) == DB_OK);
    i = 0;
    while (db_next(s, &b) == DB_ROW) {
        for (j = 0; j < b->row_count; j++, i++) {
            CHECK(b->columns[0].integers[j] == (long)(39-i/40));
            CHECK(b->columns[1].integers[j] == (long)(i%40));
        }
    }
    CHECK(i == 1600 && db_next(s, &b) == DB_DONE);
    db_sort_stats(s, &stats);
    CHECK(stats.method == DB_SORT_EXTERNAL && stats.input_rows == 6400 && stats.duplicates_removed == 4800);
    CHECK(stats.initial_runs > 1 && stats.merge_passes > 1);
    db_memory_stats(db, &memory); CHECK(memory.peak <= config.memory_limit);
    db_reset(s); db_sort_stats(s, &stats); CHECK(stats.method == DB_SORT_NONE && !stats.initial_runs);
    db_finalize(s); close_db(db);
}

static void test_spill_lifetimes(void)
{
    static const char bytes[] = { 'x', 0, 'y' };
    db_t *db;
    db_config_t config;
    db_stmt_t *ins, *a, *b, *write;
    db_sort_stats_t stats;
    const db_batch_t *first, *second;
    size_t i;
    db_config_init(&config); config.batch_rows = 2;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, s TEXT)");
    ins = prepare(db, "INSERT INTO t VALUES (?,?)");
    for (i = 0; i < 9; i++) {
        CHECK(db_bind_integer(ins, 1, (long)i) == DB_OK);
        if (i < 5) CHECK(db_bind_text(ins, 2, bytes, sizeof(bytes)) == DB_OK);
        else if (i < 7) CHECK(db_bind_text(ins, 2, "", 0) == DB_OK);
        else CHECK(db_bind_null(ins, 2) == DB_OK);
        CHECK(db_execute(ins) == DB_OK);
    }
    db_finalize(ins);
    db_set_sort_memory(db, 1);
    a = prepare(db, "SELECT DISTINCT id,s FROM t ORDER BY s DESC NULLS LAST "
                    "FETCH FIRST 1 ROW WITH TIES");
    b = prepare(db, "SELECT DISTINCT s FROM t ORDER BY 1 NULLS LAST");
    write = prepare(db, "UPDATE t SET s=s WHERE id=1234");
    CHECK(db_execute(a) == DB_OK && db_next(a, &first) == DB_ROW && first->row_count == 2);
    CHECK(db_execute(b) == DB_OK && db_next(b, &second) == DB_ROW && second->row_count == 2);
    CHECK(second->columns[0].valid[0] && second->columns[0].texts[0].size == 0);
    CHECK(second->columns[0].texts[1].size == 3 && !memcmp(second->columns[0].texts[1].data, bytes, 3));
    CHECK(db_next(b, &second) == DB_ROW && second->row_count == 1 && !second->columns[0].valid[0]);
    db_finalize(b);
    CHECK(first->columns[1].texts[0].size == 3 && !memcmp(first->columns[1].texts[0].data, bytes, 3));
    CHECK(first->columns[1].texts[1].size == 3 && !memcmp(first->columns[1].texts[1].data, bytes, 3));
    CHECK(db_execute(write) == DB_BUSY && db_vacuum(db) == DB_BUSY);
    CHECK(db_next(a, &first) == DB_ROW && first->row_count == 2);
    CHECK(db_next(a, &first) == DB_ROW && first->row_count == 1);
    CHECK(db_next(a, &first) == DB_DONE && db_execute(write) == DB_OK);
    CHECK(db_execute(a) == DB_OK && db_next(a, &first) == DB_ROW);
    db_cancel(a); CHECK(db_next(a, &first) == DB_CANCELLED);
    db_finalize(a); db_finalize(write);
    CHECK(row_count(db, "SELECT id FROM t ORDER BY s NULLS FIRST FETCH NEXT ROW WITH TIES") == 2);
    CHECK(row_count(db, "SELECT s FROM t ORDER BY id OFFSET 30 ROWS FETCH NEXT 2 ROWS ONLY") == 0);
    CHECK(row_count(db, "SELECT s FROM t ORDER BY id FETCH FIRST 0 ROWS WITH TIES") == 0);
    expect_error(db, "SELECT 1 FETCH FIRST ROW WITH TIES", DB_SYNTAX);
    expect_error(db, "SELECT 1 LIMIT 1 FETCH FIRST ROW ONLY", DB_SYNTAX);
    scalar(db, "SELECT NULL IS NOT TRUE AND NULL IS NOT FALSE AND NULL IS UNKNOWN", DB_BOOLEAN, 1);
    expect_error(db, "SELECT 42 IS UNKNOWN", DB_TYPE);
    expect_error(db, "SELECT 'x' IS DISTINCT FROM 1", DB_TYPE);
    a = prepare(db, "SELECT COUNT(*) FROM t a LEFT JOIN t b ON a.s IS NOT DISTINCT FROM b.s");
    CHECK(strstr(db_explain(a), "HASH JOIN") != NULL);
    CHECK(db_execute(a) == DB_OK && db_next(a, &first) == DB_ROW && first->columns[0].integers[0] == 33);
    db_finalize(a);
    a = prepare(db, "SELECT COUNT(*) FROM t a LEFT JOIN t b ON a.s IS NOT DISTINCT FROM b.s AND b.id<3 "
                    "WHERE a.id>0 AND a.id=8");
    CHECK(strstr(db_explain(a), "SEARCH USING INTEGER PRIMARY KEY | FILTER LEFT INPUT | LEFT HASH JOIN") != NULL);
    CHECK(db_execute(a) == DB_OK && db_next(a, &first) == DB_ROW && first->columns[0].integers[0] == 1);
    db_finalize(a);
    a = prepare(db, "SELECT a.id FROM t a JOIN t b ON a.s=b.s AND b.id=a.id WHERE a.id=1 OR a.id=2");
    CHECK(strstr(db_explain(a), "PRIMARY KEY MULTI-PROBE | FILTER LEFT INPUT | INNER JOIN USING INTEGER PRIMARY KEY") != NULL);
    db_finalize(a);
    CHECK(execute(db, "UPDATE t SET s=NULL WHERE id=1 AND id<0") == 0);
    CHECK(execute(db, "DELETE FROM t WHERE s IS NULL AND id=0") == 0);
    execute(db, "DELETE FROM t WHERE id=0");
    a = prepare(db, "SELECT id FROM t WHERE id IS NOT DISTINCT FROM 7");
    CHECK(strstr(db_explain(a), "PRIMARY KEY") != NULL);
    execute(db, "BEGIN"); CHECK(db_vacuum(db) == DB_STATE); execute(db, "ROLLBACK");
    CHECK(db_vacuum(db) == DB_OK);
    CHECK(db_execute(a) == DB_OK && db_next(a, &first) == DB_ROW && first->columns[0].integers[0] == 7);
    db_finalize(a);
    db_set_sort_memory(db, 0);
    a = prepare(db, "SELECT DISTINCT id FROM t ORDER BY id FETCH FIRST 1 ROW ONLY");
    CHECK(db_execute(a) == DB_OK && db_next(a, &first) == DB_ROW);
    /* DISTINCT on the key is no-op; primary key order reads one row. */
    db_sort_stats(a, &stats); CHECK(stats.method == DB_SORT_TOP_N && stats.input_rows == 1);
    db_finalize(a);
    db_set_sort_memory(db, 100000);
    a = prepare(db, "SELECT DISTINCT s FROM t ORDER BY s DESC");
    CHECK(db_execute(a) == DB_OK && db_next(a, &first) == DB_ROW);
    db_sort_stats(a, &stats); CHECK(stats.method == DB_SORT_MEMORY && stats.duplicates_removed == 5);
    db_finalize(a); close_db(db);
}

static void test_parameterized_top_n(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *batch;
    db_sort_stats_t stats;

    db = open_db(NULL);
    execute(db, "CREATE TABLE items(id INT PRIMARY KEY)");
    execute(db, "INSERT INTO items VALUES (1),(4),(2),(3)");
    db_set_sort_memory(db, 256);
    s = prepare(db, "SELECT id FROM items ORDER BY id DESC LIMIT ? OFFSET ?");
    CHECK(strstr(db_explain(s), "ADAPTIVE TOP-N") != NULL);

    CHECK(db_bind_integer(s, 1, 1) == DB_OK);
    CHECK(db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->row_count == 1 && batch->columns[0].integers[0] == 3);
    db_sort_stats(s, &stats);
    /* In primary key order, LIMIT 1 OFFSET 1 reads two rows. */
    CHECK(stats.method == DB_SORT_TOP_N && stats.input_rows == 2);

    db_reset(s);
    CHECK(db_bind_integer(s, 1, 1000) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->row_count == 3 && batch->columns[0].integers[0] == 3 &&
          batch->columns[0].integers[2] == 1);
    db_sort_stats(s, &stats);
    CHECK(stats.method == DB_SORT_MEMORY || stats.method == DB_SORT_EXTERNAL);
    CHECK(db_next(s, &batch) == DB_DONE);

    CHECK(db_bind_integer(s, 1, 0) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_DONE);
    db_sort_stats(s, &stats);
    CHECK(stats.method == DB_SORT_NONE);

    CHECK(db_bind_integer(s, 1, 1) == DB_OK);
    CHECK(db_bind_integer(s, 2, 0) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->row_count == 1 && batch->columns[0].integers[0] == 4);
    db_sort_stats(s, &stats);
    CHECK(stats.method == DB_SORT_TOP_N);
    db_finalize(s);
    close_db(db);
}

static void test_hash_join_budget(void)
{
    static const char filler[65536] = {0};
    db_t *db;
    db_config_t config;
    db_memory_stats_t memory;
    db_stmt_t *s, *hold;
    const db_batch_t *batch;
    db_status_t status;
    size_t i, n, space;
    char sql[96];
    db_config_init(&config);
    config.memory_limit = sizeof(filler);
    config.batch_rows = 5;
    db = open_db(&config);
    execute(db, "CREATE TABLE l(k INT)");
    execute(db, "CREATE TABLE r(id INT PRIMARY KEY,k INT)");
    execute(db, "INSERT INTO l VALUES (1),(NULL),(200)");
    for (i = 0; i < 80; i++) {
        sprintf(sql, "INSERT INTO r VALUES (%lu,%lu)", (unsigned long)i, (unsigned long)(i%2));
        execute(db, sql);
    }
    s = prepare(db, "SELECT l.k,r.id FROM l LEFT JOIN r ON r.k=l.k");
    CHECK(strstr(db_explain(s), "LEFT HASH JOIN") != NULL);
    hold = prepare(db, "SELECT ?");
    CHECK(db_execute(s) == DB_OK);
    db_memory_stats(db, &memory);
    space = memory.limit - memory.used;
    CHECK(space > 512 && space < sizeof(filler));
    CHECK(db_bind_text(hold, 1, filler, space-256) == DB_OK);
    n = 0;
    while ((status = db_next(s, &batch)) == DB_ROW) {
        for (i = 0; i < batch->row_count; i++, n++) {
            if (n < 40) CHECK(batch->columns[1].valid[i] && batch->columns[1].integers[i] == (long)n*2+1);
            else CHECK(!batch->columns[1].valid[i]);
        }
    }
    CHECK(status == DB_DONE && n == 42);
    db_finalize(hold);
    execute(db, "DELETE FROM r WHERE id=1 OR id=3");
    execute(db, "UPDATE r SET k=1 WHERE id=0");
    CHECK(db_execute(s) == DB_OK);
    n = 0;
    while ((status = db_next(s, &batch)) == DB_ROW) n += batch->row_count;
    CHECK(status == DB_DONE && n == 41);
    db_finalize(s);
    close_db(db);
}

static void test_named_joins(void)
{
    static const char *names[] = {"k", "grp", "l", "r"};
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_join_stats_t stats;
    db_status_t status;
    size_t i, n;
    db = open_db(NULL);
    execute(db, "CREATE TABLE a(l TEXT,grp INT,k INT)");
    execute(db, "CREATE TABLE b(r TEXT,k INT,grp INT)");
    execute(db, "CREATE TABLE c(k INT PRIMARY KEY)");
    execute(db, "INSERT INTO a VALUES ('al',1,5),('an',1,NULL),('am',1,2),('ad',1,2)");
    execute(db, "INSERT INTO b VALUES ('br',6,1),('bn',NULL,1),('bm',2,1),('bd',2,1)");
    execute(db, "INSERT INTO c VALUES(2),(6),(7)");
    s = prepare(db, "SELECT * FROM a FULL JOIN b USING (k,grp) ORDER BY 1");
    CHECK(db_column_count(s) == 4 && db_join_count(s) == 1);
    for (i = 0; i < 4; i++) CHECK(strcmp(db_column_name(s, i), names[i]) == 0);
    CHECK(strstr(db_explain(s), "FULL HASH JOIN (COMPOSITE KEY)") != NULL);
    CHECK(db_execute(s) == DB_OK);
    n = 0;
    while ((status = db_next(s, &b)) == DB_ROW) n += b->row_count;
    CHECK(status == DB_DONE && n == 8);
    CHECK(db_join_stats(s, 0, &stats) && stats.key_columns == 2 && stats.hash_builds == 1);
    CHECK(stats.candidates == 4 && stats.matches == 4 && stats.hash_fallbacks == 0);
    CHECK(!db_join_stats(s, 1, &stats));
    db_reset(s);
    CHECK(db_join_stats(s, 0, &stats) && !stats.candidates && !stats.hash_builds);
    db_finalize(s);
    s = prepare(db, "SELECT * FROM a NATURAL JOIN b");
    CHECK(strcmp(db_column_name(s, 0), "grp") == 0 && strcmp(db_column_name(s, 1), "k") == 0);
    db_finalize(s);
    scalar(db, "SELECT COUNT(*) FROM a FULL JOIN b USING(k,grp) FULL JOIN c USING(k) WHERE k=7",
           DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM a FULL JOIN b USING(k,grp) JOIN c USING(k) WHERE k=6",
           DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM a FULL JOIN b USING(k,grp) JOIN c ON c.k=b.k WHERE c.k=6",
           DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM a FULL JOIN b USING(grp,k) WHERE a.k IS NULL AND b.k=6",
           DB_BIGINT, 1);
    execute(db, "CREATE TABLE joined(k INT,grp INT,l TEXT,r TEXT)");
    CHECK(execute(db, "INSERT INTO joined SELECT * FROM a FULL JOIN b USING(k,grp)") == 8);
    scalar(db, "SELECT COUNT(*) FROM joined WHERE k=6 AND r='br'", DB_BIGINT, 1);
    expect_error(db, "SELECT * FROM a JOIN b USING(k,k)", DB_TYPE);
    expect_error(db, "SELECT * FROM a JOIN b USING(l)", DB_NOT_FOUND);
    expect_error(db, "SELECT * FROM a JOIN b USING(r)", DB_NOT_FOUND);
    expect_error(db, "SELECT * FROM a JOIN b USING()", DB_SYNTAX);
    expect_error(db, "SELECT * FROM a JOIN b USING(k,)", DB_SYNTAX);
    expect_error(db, "SELECT * FROM a NATURAL JOIN b ON a.k=b.k", DB_SYNTAX);
    expect_error(db, "SELECT * FROM a NATURAL JOIN b USING(k)", DB_SYNTAX);
    expect_error(db, "SELECT * FROM a CROSS JOIN b USING(k)", DB_SYNTAX);
    expect_error(db, "SELECT r FROM a JOIN b ON a.k=b.k JOIN c USING(k)", DB_TYPE);
    execute(db, "CREATE TABLE mismatch(k TEXT)");
    expect_error(db, "SELECT * FROM a JOIN mismatch USING(k)", DB_TYPE);
    close_db(db);
}

static void test_composite_join_work(void)
{
    static const char filler[131072] = {0};
    db_t *db;
    db_config_t config;
    db_stmt_t *s, *hold;
    db_memory_stats_t memory;
    db_join_stats_t stats;
    const db_batch_t *b;
    unsigned int i;
    size_t space;
    char sql[96];
    db_config_init(&config);
    config.memory_limit = sizeof(filler);
    config.batch_rows = 1;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(bucket INT,k INT)");
    for (i = 0; i < 160; i++) {
        sprintf(sql, "INSERT INTO t VALUES (1,%u)", i);
        execute(db, sql);
    }
    s = prepare(db, "SELECT COUNT(*) FROM t a FULL JOIN t b USING(bucket,k)");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 160);
    CHECK(db_next(s, &b) == DB_DONE);
    CHECK(db_join_stats(s, 0, &stats) && stats.candidates == 160 && stats.matches == 160);
    CHECK(stats.key_columns == 2 && stats.hash_probes == 160 && stats.hash_builds == 1);
    hold = prepare(db, "SELECT ?");
    CHECK(db_execute(s) == DB_OK);
    db_memory_stats(db, &memory);
    space = memory.limit - memory.used;
    CHECK(space > 2048 && space < sizeof(filler));
    CHECK(db_bind_text(hold, 1, filler, space-1024) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 160);
    CHECK(db_next(s, &b) == DB_DONE);
    CHECK(db_join_stats(s, 0, &stats) && stats.hash_fallbacks == 1 && stats.candidates == 25600);
    CHECK(stats.matches == 160);
    db_finalize(hold);
    db_finalize(s);
    close_db(db);
}

static void test_sort_groups(void)
{
    db_t *db;
    db_stmt_t *s, *insert;
    db_config_t config;
    db_sort_stats_t stats;
    const db_batch_t *batch;
    size_t pass;
    db_config_init(&config);
    config.batch_rows = 1;
    db = open_db(&config);
    execute(db, "CREATE TABLE g(k TEXT,n INT)");
    insert = prepare(db, "INSERT INTO g VALUES (?,?)");
    CHECK(db_bind_text(insert, 1, "a\0b", 3) == DB_OK);
    CHECK(db_bind_integer(insert, 2, 2) == DB_OK);
    CHECK(db_execute(insert) == DB_OK);
    CHECK(db_execute(insert) == DB_OK);
    CHECK(db_bind_integer(insert, 2, 3) == DB_OK);
    CHECK(db_execute(insert) == DB_OK);
    db_finalize(insert);
    execute(db, "INSERT INTO g VALUES (NULL,0),('z',1)");
    db_set_sort_memory(db, 1);
    s = prepare(db, "SELECT k,COUNT(DISTINCT n),SUM(DISTINCT n),"
        "MIN(k),COUNT(10/n) FILTER (WHERE n<>0) FROM g GROUP BY k ORDER BY k");
    CHECK(strstr(db_explain(s), "SORT GROUP") != NULL);
    for (pass = 0; pass < 2; pass++) {
        CHECK(db_execute(s) == DB_OK);
        CHECK(db_next(s, &batch) == DB_ROW);
        CHECK(!batch->columns[0].valid[0]);
        CHECK(batch->columns[4].integers[0] == 0);
        CHECK(db_next(s, &batch) == DB_ROW);
        CHECK(batch->columns[0].texts[0].size == 3);
        CHECK(memcmp(batch->columns[0].texts[0].data, "a\0b", 3) == 0);
        CHECK(batch->columns[1].integers[0] == 2);
        CHECK(batch->columns[2].integers[0] == 5);
        CHECK(batch->columns[3].texts[0].size == 3);
        CHECK(batch->columns[4].integers[0] == 3);
        CHECK(db_next(s, &batch) == DB_ROW);
        CHECK(db_next(s, &batch) == DB_DONE);
        db_group_sort_stats(s, &stats);
        CHECK(stats.method == DB_SORT_EXTERNAL && stats.initial_runs == 5);
        CHECK(stats.input_rows == 5 && stats.merge_passes == 3);
        db_reset(s);
        db_group_sort_stats(s, &stats);
        CHECK(stats.method == DB_SORT_NONE);
    }
    db_finalize(s);
    db_set_sort_memory(db, 0);
    s = prepare(db, "SELECT k,COUNT(*) FROM g GROUP BY k");
    CHECK(strstr(db_explain(s), "HASH GROUP") != NULL);
    db_finalize(s);
    close_db(db);
}

/* The result and both distinct argument sets exceed the entire DB budget. */
static void test_external_aggregates(void)
{
    static const char query[] = "SELECT COUNT(DISTINCT a.i*50+b.i),"
        "SUM(DISTINCT a.i*50+b.i) FROM numbers a CROSS JOIN numbers b";
    db_t *db;
    db_config_t config;
    db_stmt_t *s;
    const db_batch_t *b;
    db_sort_stats_t stats;
    db_memory_stats_t before, after;
    db_status_t status;
    size_t i, n, j;
    long id;
    unsigned char seen[2500];
    char sql[80];
    db_config_init(&config);
    config.memory_limit = 131072;
    config.batch_rows = 7;
    db = open_db(&config);
    execute(db, "CREATE TABLE numbers(i INT)");
    for (i = 0; i < 50; i++) {
        sprintf(sql, "INSERT INTO numbers VALUES (%lu)", (unsigned long)i);
        execute(db, sql);
    }
    db_set_sort_memory(db, 0);
    expect_error(db, query, DB_LIMIT);
    db_set_sort_memory(db, 2048);
    db_memory_stats(db, &before);
    s = prepare(db, query);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] == 2500 && b->columns[1].integers[0] == 3123750);
    CHECK(db_next(s, &b) == DB_DONE);
    db_distinct_sort_stats(s, &stats);
    CHECK(stats.method == DB_SORT_EXTERNAL && stats.input_rows == 5000 && stats.merge_passes > 1);
    db_finalize(s);
    s = prepare(db, "SELECT a.i*50+b.i AS k,COUNT(*) FROM numbers a CROSS JOIN numbers b GROUP BY k");
    CHECK(strstr(db_explain(s), "HYBRID HASH GROUP") != NULL);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    db_cancel(s);
    CHECK(db_next(s, &b) == DB_CANCELLED);
    execute(db, "DELETE FROM numbers WHERE FALSE");
    CHECK(db_execute(s) == DB_OK);
    n = 0;
    memset(seen, 0, sizeof(seen));
    while ((status = db_next(s, &b)) == DB_ROW) {
        for (j = 0; j < b->row_count; j++, n++) {
            id = b->columns[0].integers[j];
            CHECK(id >= 0 && id < 2500 && !seen[id] && b->columns[1].integers[j] == 1);
            seen[id] = 1;
        }
    }
    CHECK(status == DB_DONE && n == 2500);
    db_finalize(s);
    db_memory_stats(db, &after);
    CHECK(after.used == before.used && after.peak <= config.memory_limit);
    CHECK(row_count(db, "SELECT i,COUNT(*) FROM numbers GROUP BY i HAVING i>5 LIMIT 8 OFFSET 9") == 8);
    CHECK(row_count(db, "SELECT i FROM numbers GROUP BY i HAVING FALSE") == 0);
    db_set_sort_memory(db, 1);
    execute(db, "CREATE TABLE x(v INT)");
    execute(db, "INSERT INTO x VALUES(2147483647),(1),(-1),(1)");
    /* Past INTEGER's range on the way (2147483647 + 1), back in it at the end. */
    scalar(db, "SELECT SUM(DISTINCT v) FROM x", DB_BIGINT, 2147483647L);
    execute(db, "DELETE FROM x");
    execute(db, "INSERT INTO x VALUES(2147483647),(-1),(1),(-1),(NULL)");
    scalar(db, "SELECT SUM(DISTINCT v) FROM x", DB_BIGINT, 2147483647L);
    scalar(db, "SELECT SUM(DISTINCT v) FILTER (WHERE FALSE) FROM x", DB_NULL, 0);
    scalar(db, "SELECT COUNT(DISTINCT v) FILTER (WHERE FALSE) FROM x", DB_BIGINT, 0);
    close_db(db);
}

static void test_sql_extensions(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db = open_db(NULL);
    scalar(db, "SELECT CASE WHEN FALSE THEN 1/0 ELSE 6 END", DB_INTEGER, 6);
    scalar(db, "SELECT CASE 1 WHEN 1 THEN 3 WHEN 1/0 THEN 7 END", DB_INTEGER, 3);
    scalar(db, "SELECT COALESCE(NULL,9,1/0)", DB_INTEGER, 9);
    scalar(db, "SELECT (CASE WHEN TRUE THEN 2 ELSE 4 END)*COALESCE(NULL,3)", DB_INTEGER, 6);
    scalar(db, "SELECT GREATEST(NULL,-1,LEAST(NULL,3,7))", DB_INTEGER, 3);
    scalar(db, "SELECT MOD(-2147483648,-1)", DB_INTEGER, 0);
    /* SIGN of an INTEGER is a DOUBLE, as PostgreSQL's. */
    scalar(db, "SELECT CAST(SIGN(-17) AS INTEGER)%2", DB_INTEGER, -1);
    scalar(db, "SELECT OCTET_LENGTH(LTRIM(RTRIM('  ab  ')))", DB_INTEGER, 2);
    scalar(db, "SELECT 'ABC' NOT LIKE 'a%'", DB_BOOLEAN, 1);
    /* An underscore is one character, of any length in UTF-8. */
    scalar(db, "SELECT '\xc3\x9cn\xc3\xaf' LIKE '___'", DB_BOOLEAN, 1);
    scalar(db, "SELECT '\xc3\x9cn\xc3\xaf' LIKE '_____'", DB_BOOLEAN, 0);
    scalar(db, "SELECT 'a\xc3\x9c' LIKE '%_'", DB_BOOLEAN, 1);
    scalar(db, "SELECT 'x\xc3\xb1y' LIKE 'x_y'", DB_BOOLEAN, 1);
    scalar(db, "SELECT 'x\xc3\xb1y\xc3\xb1y' LIKE '%_y_y'", DB_BOOLEAN, 1);
    expect_error(db, "SELECT ABS(-2147483648)", DB_RANGE);
    expect_error(db, "SELECT MOD(1,0)", DB_RANGE);
    expect_error(db, "SELECT 1 IN (NULL,'x')", DB_TYPE);
    expect_error(db, "SELECT 5 BETWEEN 7 AND 'a'", DB_TYPE);
    expect_error(db, "SELECT CASE WHEN TRUE THEN 1 ELSE 'x' END", DB_TYPE);
    expect_error(db, "SELECT 'x' LIKE 'x!' ESCAPE '!'", DB_RANGE);
    expect_error(db, "SELECT 1 IN ()", DB_SYNTAX);
    expect_error(db, "SELECT COALESCE(1)", DB_SYNTAX);
    execute(db, "CREATE TABLE textkey(v TEXT,PRIMARY KEY(v))");
    expect_error(db, "INSERT INTO textkey VALUES('a'),('a')", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE bad(v INT,PRIMARY KEY(x))", DB_NOT_FOUND);
    expect_error(db, "CREATE TABLE bad(v INT PRIMARY KEY,PRIMARY KEY(v))", DB_CONSTRAINT);
    execute(db, "CREATE TABLE a(id INT,b BOOLEAN,PRIMARY KEY(id))");
    CHECK(execute(db, "INSERT INTO a VALUES(1,TRUE),(2,FALSE),(2,NULL) ON CONFLICT DO NOTHING")==2);
    scalar(db, "SELECT EVERY(b) FROM a", DB_BOOLEAN, 0);
    scalar(db, "SELECT BOOL_OR(b) FROM a", DB_BOOLEAN, 1);
    scalar(db, "SELECT BOOL_AND(b) FILTER (WHERE FALSE) FROM a", DB_NULL, 0);
    expect_error(db, "SELECT EVERY(id) FROM a", DB_TYPE);
    expect_error(db, "INSERT INTO a VALUES (9,TRUE),(NULL,TRUE) ON CONFLICT DO NOTHING", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO a VALUES (9,TRUE) ON CONFLICT(b) DO NOTHING", DB_CONSTRAINT);
    CHECK(execute(db, "INSERT INTO a DEFAULT VALUES") == 1);
    scalar(db, "SELECT id FROM a WHERE b IS NULL", DB_INTEGER, 3);
    CHECK(execute(db, "DELETE FROM a WHERE id = 3") == 1);
    expect_error(db, "INSERT INTO a SELECT id+1,b FROM a", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO a SELECT b,id FROM a WHERE FALSE", DB_TYPE);
    CHECK(row_count(db,"SELECT * FROM a")==2);
    s = prepare(db, "INSERT INTO a SELECT id+?,b FROM a ORDER BY id LIMIT ? ON CONFLICT DO NOTHING");
    CHECK(db_parameter_count(s)==2);
    CHECK(db_execute(s)==DB_STATE);
    CHECK(db_bind_integer(s,1,100)==DB_OK && db_bind_integer(s,2,2)==DB_OK);
    execute(db, "BEGIN");
    CHECK(db_execute(s)==DB_OK && db_changes(s)==2);
    CHECK(db_execute(s)==DB_OK && db_changes(s)==0);
    execute(db, "ROLLBACK");
    CHECK(row_count(db,"SELECT * FROM a")==2);
    CHECK(db_clear_bindings(s)==DB_OK && db_execute(s)==DB_STATE);
    db_finalize(s);
    s = prepare(db,"SELECT id FROM a ORDER BY id OFFSET ? ROWS FETCH FIRST ? ROWS WITH TIES");
    CHECK(db_bind_integer(s,1,1)==DB_OK && db_bind_integer(s,2,1)==DB_OK);
    CHECK(db_execute(s)==DB_OK && db_next(s,&b)==DB_ROW && b->columns[0].integers[0]==2);
    CHECK(db_next(s,&b)==DB_DONE && db_bind_integer(s,1,-1)==DB_OK && db_execute(s)==DB_RANGE);
    CHECK(db_bind_null(s,1)==DB_OK && db_execute(s)==DB_TYPE);
    db_finalize(s);
    close_db(db);
}

static void test_varchar_upsert(void)
{
    db_t *db;
    db_stmt_t *s;
    db = open_db(NULL);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, v VARCHAR(2), raw TEXT, u CHARACTER VARYING)");
    expect_error(db, "CREATE TABLE z(v VARCHAR(0))", DB_RANGE);
    s = prepare(db, "INSERT INTO t VALUES (1,?,?,NULL)");
    CHECK(db_bind_text(s,1,"a\0",2)==DB_OK && db_bind_text(s,2,"\377",1)==DB_OK);
    CHECK(db_execute(s)==DB_OK);
    scalar(db,"SELECT CHARACTER_LENGTH(v) FROM t",DB_INTEGER,2);
    expect_error(db,"SELECT CHAR_LENGTH(raw) FROM t",DB_TYPE);
    CHECK(db_bind_text(s,1,"\300\257",2)==DB_OK && db_execute(s)==DB_TYPE);
    CHECK(db_bind_text(s,1,"\355\240\200",3)==DB_OK && db_execute(s)==DB_TYPE);
    CHECK(db_bind_text(s,1,"\364\220\200\200",4)==DB_OK && db_execute(s)==DB_TYPE);
    CHECK(db_bind_text(s,1,"\342\202",2)==DB_OK && db_execute(s)==DB_TYPE);
    db_finalize(s);
    expect_error(db,"UPDATE t SET v='abc'",DB_CONSTRAINT);
    expect_error(db,"INSERT INTO t(id,v) SELECT 2,'abc'",DB_CONSTRAINT);
    execute(db,"BEGIN");
    execute(db,"INSERT INTO t(id,v) VALUES (9,'ok')");
    execute(db,"SAVEPOINT a");
    CHECK(execute(db,"INSERT INTO t(id,v) VALUES (1,'zz'),(2,'z'),(2,'xx') "
                     "ON CONFLICT(id) DO UPDATE SET v=excluded.v")==3);
    execute(db,"ROLLBACK TO a");
    CHECK(row_count(db,"SELECT * FROM t WHERE id=2")==0);
    expect_error(db,"INSERT INTO t(id,raw) VALUES (3,'ok'),(1,'long') "
                    "ON CONFLICT DO UPDATE SET v=excluded.raw",DB_CONSTRAINT);
    CHECK(row_count(db,"SELECT * FROM t WHERE id=3")==0);
    execute(db,"COMMIT");
    CHECK(row_count(db,"SELECT * FROM t WHERE id=9")==1);
    CHECK(execute(db,"INSERT INTO t(id) VALUES(1) ON CONFLICT DO UPDATE SET id=excluded.id")==1);
    close_db(db);
}

static void test_computed_upsert(void)
{
    db_t *db;
    db_stmt_t *s;
    db = open_db(NULL);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, n INT, m INT)");
    execute(db, "INSERT INTO t VALUES (1,3,7),(2,9,8)");
    CHECK(execute(db, "INSERT INTO t VALUES(1,2,0),(2,3,0),(1,4,0) "
                      "ON CONFLICT(id) DO UPDATE SET n=t.n+excluded.n, m=n WHERE m<8")==2);
    scalar(db, "SELECT n*10+m FROM t WHERE id=1", DB_INTEGER, 95);
    CHECK(execute(db, "INSERT INTO t(id) VALUES(1) ON CONFLICT DO UPDATE SET n=1/0 WHERE NULL")==0);
    CHECK(execute(db, "INSERT INTO t(id) VALUES(3) ON CONFLICT DO UPDATE SET n=1/0")==1);
    execute(db, "BEGIN");
    execute(db, "SAVEPOINT a");
    execute(db, "INSERT INTO t VALUES(1,20,0),(1,30,0) ON CONFLICT DO UPDATE SET id=excluded.n");
    scalar(db, "SELECT n FROM t WHERE id=20", DB_INTEGER, 9);
    scalar(db, "SELECT n FROM t WHERE id=1", DB_INTEGER, 30);
    expect_error(db, "INSERT INTO t(id) VALUES(4),(20) ON CONFLICT DO UPDATE SET id=2", DB_CONSTRAINT);
    CHECK(row_count(db, "SELECT * FROM t WHERE id=4")==0);
    scalar(db, "SELECT n FROM t WHERE id=20", DB_INTEGER, 9);
    execute(db, "ROLLBACK TO a");
    scalar(db, "SELECT n FROM t WHERE id=1", DB_INTEGER, 9);
    CHECK(row_count(db, "SELECT * FROM t WHERE id=20")==0);
    execute(db, "COMMIT");
    s = prepare(db, "INSERT INTO t(id,n) SELECT ?,? ON CONFLICT DO UPDATE SET n=excluded.n+? WHERE ?");
    CHECK(db_parameter_count(s)==4);
    CHECK(db_bind_integer(s,1,1)==DB_OK && db_bind_integer(s,2,10)==DB_OK);
    CHECK(db_bind_integer(s,3,2)==DB_OK && db_bind_boolean(s,4,1)==DB_OK);
    CHECK(db_execute(s)==DB_OK && db_changes(s)==1);
    scalar(db, "SELECT n FROM t WHERE id=1", DB_INTEGER, 12);
    CHECK(db_bind_null(s,4)==DB_OK && db_execute(s)==DB_OK && db_changes(s)==0);
    CHECK(db_bind_integer(s,4,1)==DB_OK && db_execute(s)==DB_TYPE);
    CHECK(db_clear_bindings(s)==DB_OK && db_execute(s)==DB_STATE);
    CHECK(db_bind_integer(s,3,4)==DB_OK && db_bind_boolean(s,4,1)==DB_OK && db_execute(s)==DB_STATE);
    CHECK(db_bind_integer(s,5,0)==DB_RANGE);
    db_finalize(s);
    expect_error(db, "INSERT INTO t(id) VALUES(t.id) ON CONFLICT DO UPDATE SET n=2", DB_NOT_FOUND);
    expect_error(db, "INSERT INTO t(id) VALUES(1) ON CONFLICT DO UPDATE SET n=wrong.n", DB_NOT_FOUND);
    expect_error(db, "INSERT INTO t(id) VALUES(1) ON CONFLICT DO UPDATE SET n=1,n=2", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO t(id) VALUES(1) ON CONFLICT DO UPDATE SET n=SUM(n)", DB_TYPE);
    expect_error(db, "INSERT INTO t(id) VALUES(1) ON CONFLICT DO UPDATE SET n='x'", DB_TYPE);
    expect_error(db, "INSERT INTO t(id) VALUES(1) ON CONFLICT DO UPDATE SET n=1 WHERE 1", DB_TYPE);
    close_db(db);
}

/* 0.91.0 binary strings through the C API: db_bind_blob with NUL octets,
 * DB_BINARY vectors holding raw octets, keys, sorts, and allocation
 * failures while binding, inserting and reading. */
static void test_binary_strings(void)
{
    static const char blob[] = {'\0', '\1', '\377', '\0'};
    db_t *db;
    db_stmt_t *s;
    db_config_t config;
    db_memory_stats_t memory;
    fault_allocator_t fault;
    const db_batch_t *batch;
    db_status_t status;
    size_t nth, failures;
    db = open_db(NULL);
    execute(db, "CREATE TABLE b(k VARBINARY(8) PRIMARY KEY, f BINARY(3), l BLOB)");
    s = prepare(db, "INSERT INTO b VALUES (?, ?, ?)");
    CHECK(db_bind_blob(s, 1, blob, 4) == DB_OK && db_bind_blob(s, 2, blob + 1, 2) == DB_OK);
    CHECK(db_bind_blob(s, 3, NULL, 0) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_bind_blob(s, 1, NULL, 1) == DB_ERROR);
    CHECK(db_bind_text(s, 1, "text", 4) == DB_OK && db_execute(s) == DB_TYPE);
    CHECK(db_bind_blob(s, 1, blob, 1) == DB_OK && db_execute(s) == DB_OK);
    db_finalize(s);
    s = prepare(db, "SELECT k, f, l, OCTET_LENGTH(k) FROM b ORDER BY k DESC");
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW && batch->row_count == 2);
    CHECK(batch->columns[0].type == DB_BINARY && batch->columns[1].type == DB_BINARY);
    CHECK(batch->columns[0].texts[0].size == 4 && !memcmp(batch->columns[0].texts[0].data, blob, 4));
    CHECK(batch->columns[0].texts[1].size == 1 && batch->columns[0].texts[1].data[0] == '\0');
    CHECK(batch->columns[1].texts[0].size == 3 && !memcmp(batch->columns[1].texts[0].data, "\1\377\0", 3));
    CHECK(batch->columns[2].valid[0] && batch->columns[2].texts[0].size == 0);
    CHECK(batch->columns[3].integers[0] == 4 && batch->columns[3].integers[1] == 1);
    db_finalize(s);
    scalar(db, "SELECT COUNT(*) FROM b WHERE k > X'00' AND k < X'01'", DB_BIGINT, 1);
    scalar(db, "SELECT POSITION(X'FF' IN f) FROM b WHERE k = X'00'", DB_INTEGER, 2);
    expect_error(db, "INSERT INTO b(k) VALUES (X'010203040506070809')", DB_CONSTRAINT);
    /* A quoted string reads as bytea's text beside a binary string; a
     * text value does not compare with one. */
    scalar(db, "SELECT COUNT(*) FROM b WHERE k = 'x' OR k = '\\x0001'", DB_BIGINT, 0);
    scalar(db, "SELECT COUNT(*) FROM b WHERE k = '\\x00'", DB_BIGINT, 1);
    expect_error(db, "SELECT k FROM b WHERE k = CAST('x' AS TEXT)", DB_TYPE);
    close_db(db);
    /* Allocation failures: the statement fails whole or succeeds whole. */
    failures = 0;
    for (nth = 1; nth < 400; nth++) {
        memset(&fault, 0, sizeof(fault));
        db_config_init(&config);
        config.allocate = fault_allocate; config.release = fault_release;
        config.allocator_user = &fault;
        db = open_db(&config);
        execute(db, "CREATE TABLE b(k VARBINARY(8) PRIMARY KEY, l BLOB)");
        execute(db, "INSERT INTO b VALUES (X'01', X'AA'), (X'02', X'BBBB')");
        s = prepare(db, "INSERT INTO b VALUES (?, ? || X'00FF')");
        fault.calls = 0; fault.fail_at = nth;
        status = db_bind_blob(s, 1, blob, 3);
        if (status == DB_OK) status = db_bind_blob(s, 2, blob, 4);
        if (status == DB_OK) status = db_execute(s);
        fault.fail_at = 0;
        CHECK(status == DB_OK || status == DB_NOMEM);
        db_finalize(s);
        CHECK(row_count(db, "SELECT k FROM b ORDER BY l DESC") == (status == DB_OK ? 3U : 2U));
        if (status == DB_OK)
            scalar(db, "SELECT OCTET_LENGTH(l) FROM b WHERE k = X'0001FF'", DB_INTEGER, 6);
        db_memory_stats(db, &memory);
        CHECK(memory.used == fault.bytes);
        close_db(db);
        CHECK(fault.blocks == 0 && fault.bytes == 0);
        if (status == DB_OK) break;
        failures++;
    }
    CHECK(nth < 400 && failures > 3);
    printf("binary string allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_fixed_char(void)
{
    db_t *db;
    db_stmt_t *s;
    int pass;
    db = open_db(NULL);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, c CHAR(3), d CHARACTER, v CHAR VARYING(3))");
    execute(db, "INSERT INTO t VALUES (1,'a','a','a'),(2,'a    ','b','a '),(3,'b','b','b')");
    scalar(db, "SELECT CHAR_LENGTH(d) FROM t WHERE id=1", DB_INTEGER, 1);
    scalar(db, "SELECT CHAR_LENGTH(c) FROM t WHERE id=1", DB_INTEGER, 3);
    scalar(db, "SELECT OCTET_LENGTH(c) FROM t WHERE id=2", DB_INTEGER, 3);
    scalar(db, "SELECT c=v FROM t WHERE id=2", DB_BOOLEAN, 0);
    scalar(db, "SELECT c=d FROM t WHERE id=1", DB_BOOLEAN, 1);
    scalar(db, "SELECT c LIKE 'a__' FROM t WHERE id=1", DB_BOOLEAN, 1);
    expect_error(db, "UPDATE t SET c='abcd' WHERE id=1", DB_CONSTRAINT);
    expect_error(db, "UPDATE t SET v='ab c' WHERE id=1", DB_CONSTRAINT);
    /* Store assignment cuts excess spaces from VARCHAR as from CHAR. */
    CHECK(execute(db, "UPDATE t SET v='a   ' WHERE id=1") == 1);
    scalar(db, "SELECT OCTET_LENGTH(v) FROM t WHERE id=1", DB_INTEGER, 3);
    CHECK(execute(db, "UPDATE t SET v='a' WHERE id=1") == 1);
    expect_error(db, "CREATE TABLE bad(c CHAR(0))", DB_RANGE);
    for (pass=0; pass<2; pass++) {
        db_set_sort_memory(db, (size_t)pass);
        CHECK(row_count(db, "SELECT a.id,b.id FROM t a JOIN t b ON a.c=b.v")==3);
        scalar(db, "SELECT COUNT(DISTINCT c) FROM t", DB_BIGINT, 2);
        CHECK(row_count(db, "SELECT DISTINCT CASE WHEN id=1 THEN v ELSE c END AS k "
                            "FROM t ORDER BY k")==2);
        CHECK(row_count(db, "SELECT DISTINCT c FROM t ORDER BY c")==2);
        scalar(db, "SELECT COUNT(*) FROM t GROUP BY c HAVING c='a'", DB_BIGINT, 2);
    }
    s = prepare(db, "INSERT INTO t(id,c) VALUES(4,?)");
    CHECK(db_bind_text(s,1,"a\0",2)==DB_OK && db_execute(s)==DB_OK);
    scalar(db, "SELECT OCTET_LENGTH(c) FROM t WHERE id=4", DB_INTEGER, 3);
    CHECK(db_bind_text(s,1,"\377",1)==DB_OK && db_execute(s)==DB_TYPE);
    db_finalize(s);
    close_db(db);
}

static void test_smallint_and_text_functions(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db = open_db(NULL);
    execute(db, "CREATE TABLE numbers(n SMALLINT PRIMARY KEY, q SMALLINT)");
    execute(db, "INSERT INTO numbers VALUES(-32768,32767),(32767,-32768),(0,NULL)");
    scalar(db, "SELECT q+1 FROM numbers WHERE n=-32768", DB_INTEGER, 32768);
    expect_error(db, "UPDATE numbers SET q=q+1 WHERE n=-32768", DB_RANGE);
    expect_error(db, "INSERT INTO numbers(n) SELECT -32769", DB_RANGE);
    expect_error(db, "INSERT INTO numbers(n) VALUES(1),(0) ON CONFLICT DO UPDATE SET n=40000", DB_RANGE);
    CHECK(row_count(db, "SELECT * FROM numbers WHERE n=1")==0);
    execute(db, "INSERT INTO numbers(n) VALUES(0) ON CONFLICT DO UPDATE SET n=n-1");
    scalar(db, "SELECT q FROM numbers WHERE n=-1", DB_NULL, 0);
    scalar(db, "SELECT SUBSTRING('abc' FROM 0 FOR 2)='a'", DB_BOOLEAN, 1);
    scalar(db, "SELECT SUBSTRING('abc' FROM -2147483648 FOR 2147483647)=''", DB_BOOLEAN, 1);
    scalar(db, "SELECT SUBSTRING('abc' FOR 2)='ab'", DB_BOOLEAN, 1);
    scalar(db, "SELECT SUBSTRING('abc' FROM 2147483647)=''", DB_BOOLEAN, 1);
    scalar(db, "SELECT SUBSTRING('abc' FROM NULL)", DB_NULL, 0);
    scalar(db, "SELECT SUBSTRING('abc',2,2)='bc'", DB_BOOLEAN, 1);
    expect_error(db, "SELECT SUBSTRING('abc',1,-1)", DB_RANGE);
    expect_error(db, "SELECT SUBSTRING(3 FROM 1)", DB_TYPE);
    expect_error(db, "SELECT SUBSTRING('abc' FROM FALSE)", DB_TYPE);
    expect_error(db, "SELECT POSITION(1 IN 'xyz')", DB_TYPE);
    scalar(db, "SELECT POSITION('' IN '')", DB_INTEGER, 1);
    scalar(db, "SELECT POSITION('z' IN 'abc')", DB_INTEGER, 0);
    scalar(db, "SELECT POSITION(NULL IN 'abc')", DB_NULL, 0);
    s = prepare(db, "SELECT SUBSTRING(? FROM 2 FOR 2),POSITION(? IN ?)");
    CHECK(db_bind_text(s,1,"a\0\303\251z",5)==DB_OK);
    CHECK(db_bind_text(s,2,"\0z",2)==DB_OK && db_bind_text(s,3,"\303\251\0z",4)==DB_OK);
    CHECK(db_execute(s)==DB_OK && db_next(s,&b)==DB_ROW);
    CHECK(b->columns[0].texts[0].size==3 && !memcmp(b->columns[0].texts[0].data,"\0\303\251",3));
    CHECK(b->columns[1].integers[0]==2);
    db_reset(s);
    CHECK(db_bind_text(s,1,"a\377",2)==DB_OK && db_execute(s)==DB_OK && db_next(s,&b)==DB_TYPE);
    db_reset(s);
    CHECK(db_bind_text(s,1,"",0)==DB_OK && db_bind_text(s,2,"\377",1)==DB_OK);
    CHECK(db_execute(s)==DB_OK && db_next(s,&b)==DB_TYPE);
    db_finalize(s);
    close_db(db);
}

static void test_wide_numeric(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    int pass;
    db = open_db(NULL);
    execute(db,"CREATE TABLE t(id BIGINT PRIMARY KEY,v DECIMAL(38,2))");
    s = prepare(db,"INSERT INTO t VALUES(?,?)");
    CHECK(db_bind_bigint(s,1,"-9223372036854775808")==DB_OK);
    CHECK(db_bind_decimal(s,2,"-123456789012345678901234567890.995")==DB_OK);
    CHECK(db_bind_bigint(s,1,"9223372036854775808")==DB_RANGE);
    CHECK(db_bind_decimal(s,2,"4.2x")==DB_TYPE && db_execute(s)==DB_OK);
    db_finalize(s);
    s = prepare(db,"SELECT id,v FROM t");
    CHECK(db_execute(s)==DB_OK && db_next(s,&b)==DB_ROW);
    CHECK(b->columns[0].type==DB_BIGINT && b->columns[1].type==DB_DECIMAL);
    CHECK(!strcmp(b->columns[0].texts[0].data,"-9223372036854775808"));
    CHECK(!strcmp(b->columns[1].texts[0].data,"-123456789012345678901234567891.00"));
    db_finalize(s);
    execute(db,"INSERT INTO t VALUES(1,1.005),(9223372036854775807,1.010)");
    execute(db,"CREATE TABLE k(v INT)");
    execute(db,"INSERT INTO k VALUES(1),(2)");
    scalar(db,"SELECT COUNT(*) FROM k JOIN t ON k.v=t.id",DB_BIGINT,1);
    scalar(db,"SELECT COUNT(*) FROM t JOIN k ON t.id=k.v",DB_BIGINT,1);
    for (pass=0; pass<2; pass++) {
        db_set_sort_memory(db,(size_t)pass);
        scalar(db,"SELECT COUNT(DISTINCT v) FROM t",DB_BIGINT,2);
        scalar(db,"SELECT COUNT(*) FROM t GROUP BY v HAVING v=1.0100",DB_BIGINT,2);
        CHECK(row_count(db,"SELECT DISTINCT v FROM t ORDER BY v")==2);
    }
    scalar(db,"SELECT v=1.01 FROM t WHERE id=1.000",DB_BOOLEAN,1);
    scalar(db,"SELECT COUNT(*) FROM t WHERE id=1.1",DB_BIGINT,0);
    scalar(db,"SELECT ABS(CAST(-5 AS BIGINT))=5 AND SIGN(-0.2)=-1",DB_BOOLEAN,1);
    scalar(db,"SELECT (CASE WHEN TRUE THEN 1 ELSE 2.0 END)+2147483647=2147483648",DB_BOOLEAN,1);
    scalar(db,"SELECT CAST(NULL AS DECIMAL(8,2))",DB_NULL,0);
    expect_error(db,"SELECT 9223372036854775807+1",DB_RANGE);
    expect_error(db,"SELECT -9223372036854775808/-1",DB_RANGE);
    /* An integer literal past BIGINT is an exact DECIMAL, to 38 digits. */
    scalar(db,"SELECT 9223372036854775808=CAST('9223372036854775808' AS DECIMAL(38,0))",DB_BOOLEAN,1);
    scalar(db,"SELECT -9223372036854775809<-9223372036854775808",DB_BOOLEAN,1);
    expect_error(db,"SELECT 123456789012345678901234567890123456789",DB_RANGE);
    expect_error(db,"SELECT 1.0/0",DB_RANGE);
    expect_error(db,"SELECT CAST(99.995 AS DECIMAL(4,2))",DB_RANGE);
    scalar(db,"SELECT CAST(1.1 AS BIGINT)=1",DB_BOOLEAN,1);
    expect_error(db,"CREATE TABLE bad(v DECIMAL(39,2))",DB_RANGE);
    expect_error(db,"CREATE TABLE bad(v DECIMAL(2,3))",DB_RANGE);
    expect_error(db,"INSERT INTO t VALUES(2,2),(1,3) ON CONFLICT DO UPDATE SET id=9223372036854775807",DB_CONSTRAINT);
    scalar(db,"SELECT COUNT(*) FROM t WHERE id=2",DB_BIGINT,0);
    close_db(db);
}

static void test_reporting_and_defaults(void)
{
    db_t *db;
    int pass;
    db = open_db(NULL);
    execute(db, "CREATE TABLE t(id BIGINT PRIMARY KEY DEFAULT 7, k INT DEFAULT 1,"
                "v DECIMAL(6,2) NOT NULL DEFAULT 1.235, tag CHAR(3) DEFAULT 'x')");
    execute(db, "INSERT INTO t DEFAULT VALUES");
    execute(db, "INSERT INTO t(id) SELECT 8");
    execute(db, "INSERT INTO t VALUES(9,DEFAULT,4.24,DEFAULT)");
    scalar(db, "SELECT COUNT(*) FROM t WHERE tag='x' AND k=1", DB_BIGINT, 3);
    scalar(db, "SELECT v=1.24 FROM t WHERE id=7", DB_BOOLEAN, 1);
    expect_error(db, "UPDATE t SET v=NULL", DB_CONSTRAINT);
    execute(db, "BEGIN");
    execute(db, "UPDATE t SET tag=NULL, v=DEFAULT WHERE id=9");
    scalar(db, "SELECT v=1.24 AND tag IS NULL FROM t WHERE id=9", DB_BOOLEAN, 1);
    execute(db, "ROLLBACK");
    execute(db, "INSERT INTO t(id,v) VALUES(7,2) ON CONFLICT DO UPDATE SET v=DEFAULT");
    execute(db, "CREATE TABLE r(k BIGINT, label TEXT)");
    execute(db, "INSERT INTO r VALUES(1,'one'),(2,'two')");
    for (pass = 0; pass < 2; pass++) {
        db_set_sort_memory(db, (size_t)pass);
        scalar(db, "SELECT AVG(v)=2.24 FROM t", DB_BOOLEAN, 1);
        scalar(db, "SELECT AVG(DISTINCT v)=2.74 FROM t GROUP BY k", DB_BOOLEAN, 1);
        scalar(db, "SELECT AVG(v) FILTER (WHERE FALSE) FROM t", DB_NULL, 0);
        scalar(db, "SELECT COUNT(*) FROM t FULL JOIN r USING(k)", DB_BIGINT, 4);
        scalar(db, "SELECT k=2 FROM t NATURAL RIGHT JOIN r WHERE id IS NULL", DB_BOOLEAN, 1);
    }
    execute(db, "CREATE TABLE huge(v DECIMAL(38,0))");
    execute(db, "INSERT INTO huge VALUES(99999999999999999999999999999999999999.),"
                "(99999999999999999999999999999999999999.)");
    scalar(db, "SELECT AVG(v)=99999999999999999999999999999999999999. FROM huge", DB_BOOLEAN, 1);
    scalar(db, "SELECT ROUND(-125,-1)=-130 AND TRUNC(-125,-1)=-120", DB_BOOLEAN, 1);
    scalar(db, "SELECT FLOOR(-0.2)=-1 AND CEILING(-0.2)=0", DB_BOOLEAN, 1);
    scalar(db, "SELECT RIGHT('aéz',-1)='éz' AND LEFT('aéz',2)='aé'", DB_BOOLEAN, 1);
    scalar(db, "SELECT TRIM(BOTH 'é' FROM 'éxé')='x' AND BIT_LENGTH('é')=16", DB_BOOLEAN, 1);
    scalar(db, "SELECT STARTS_WITH('éx','é') AND ENDS_WITH('éx','x')", DB_BOOLEAN, 1);
    close_db(db);
}

static void test_temporal(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *batch;
    int pass;
    db = open_db(NULL);
    s = prepare(db,"SELECT ?, ?, ?, CAST(? AS TIMESTAMP(3))");
    CHECK(db_bind_date(s,1,"2024-02-29") == DB_OK);
    CHECK(db_bind_date(s,1,"1900-02-29") == DB_RANGE);
    CHECK(db_bind_time(s,2,"23:59:59.010020") == DB_OK);
    CHECK(db_bind_timestamp(s,3,"0001-01-01T00:00:00") == DB_OK);
    CHECK(db_bind_text(s,4,"2024-02-29 23:59:59.9995",24) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    CHECK(db_next(s,&batch) == DB_ROW);
    CHECK(batch->columns[0].type == DB_DATE && !strcmp(batch->columns[0].texts[0].data,"2024-02-29"));
    CHECK(batch->columns[1].type == DB_TIME && !strcmp(batch->columns[1].texts[0].data,"23:59:59.01002"));
    CHECK(batch->columns[2].type == DB_TIMESTAMP &&
          !strcmp(batch->columns[2].texts[0].data,"0001-01-01 00:00:00"));
    CHECK(!strcmp(batch->columns[3].texts[0].data,"2024-03-01 00:00:00"));
    db_finalize(s);
    scalar(db,"SELECT CAST(EXTRACT(ISOYEAR FROM DATE '2021-01-01') AS INTEGER)",DB_INTEGER,2020);
    scalar(db,"SELECT CAST(EXTRACT(WEEK FROM DATE '2021-01-01') AS INTEGER)",DB_INTEGER,53);
    scalar(db,"SELECT EXTRACT(SECOND FROM TIME '00:01:02.000003')=2.000003",DB_BOOLEAN,1);
    scalar(db,"SELECT DATE '9999-12-31' - DATE '0001-01-01'",DB_INTEGER,3652058);
    scalar(db,"SELECT TIMESTAMPDIFF(MICROSECOND, DATE '0001-01-01',"
              "TIMESTAMP '9999-12-31 23:59:59.999999')=315537897599999999",DB_BOOLEAN,1);
    scalar(db,"SELECT TIMESTAMPADD(MONTH,1,DATE '2024-01-31')=DATE '2024-02-29'",DB_BOOLEAN,1);
    scalar(db,"SELECT TIMESTAMPADD(MICROSECOND,-1,DATE '2000-03-01')="
              "TIMESTAMP '2000-02-29 23:59:59.999999'",DB_BOOLEAN,1);
    scalar(db,"SELECT CAST(TIME '23:59:59.5' AS TIME(0))=TIME '00:00:00'",DB_BOOLEAN,1);
    scalar(db,"SELECT DATE '2024-02-01' BETWEEN SYMMETRIC DATE '2024-03-01' AND DATE '2024-01-01'",
           DB_BOOLEAN,1);
    execute(db,"CREATE TABLE d(k DATE)");
    execute(db,"INSERT INTO d VALUES(DATE '2000-01-01'),(DATE '2000-01-02')");
    execute(db,"CREATE TABLE t(k TIMESTAMP, recorded TIMESTAMP DEFAULT CURRENT_TIMESTAMP)");
    execute(db,"INSERT INTO t(k) SELECT k FROM d");
    execute(db,"INSERT INTO t(k) VALUES(TIMESTAMP '2000-01-01 00:00:00.1')");
    execute(db,"CREATE TABLE audit(a TIMESTAMP DEFAULT CURRENT_TIMESTAMP,b TIMESTAMP)");
    execute(db,"INSERT INTO audit(b) SELECT CURRENT_TIMESTAMP FROM d");
    scalar(db,"SELECT COUNT(*) FROM audit WHERE a=b",DB_BIGINT,2);
    scalar(db,"SELECT COUNT(DISTINCT b) FROM audit",DB_BIGINT,1);
    for (pass=0; pass<2; pass++) {
        db_set_sort_memory(db,(size_t)pass);
        scalar(db,"SELECT COUNT(*) FROM d JOIN t USING(k)",DB_BIGINT,2);
        CHECK(row_count(db,"SELECT k FROM d FULL JOIN t USING(k) GROUP BY k ORDER BY k")==3);
        scalar(db,"SELECT COUNT(DISTINCT DATE_TRUNC('second', k)) FROM t",DB_BIGINT,2);
    }
    expect_error(db,"SELECT DATE '1900-02-29'",DB_RANGE);
    /* Fractions past microseconds round (F555). */
    scalar(db,"SELECT CAST('12:00:00.1234567' AS TIME) = TIME '12:00:00.123457'",DB_BOOLEAN,1);
    /* A zone after a TIME is read and ignored, as PostgreSQL does; other
     * text is not a time. */
    scalar(db,"SELECT CAST('12:00:00.1234567z' AS TIME) = TIME '12:00:00.123457'",DB_BOOLEAN,1);
    expect_error(db,"SELECT CAST('12:00:00.1234567q' AS TIME)",DB_RANGE);
    expect_error(db,"SELECT TIMESTAMPADD(DAY,-1,DATE '0001-01-01')",DB_RANGE);
    expect_error(db,"SELECT CAST(TIMESTAMP '9999-12-31 23:59:59.9' AS TIMESTAMP(0))",DB_RANGE);
    expect_error(db,"SELECT EXTRACT(YEAR FROM TIME '10:00:00')",DB_TYPE);
    close_db(db);
}

typedef struct scan_test {
    unsigned long rows;
    int tables, cancel;
} scan_test_t;

static db_status_t scan_test_schema(void *user, const char *name, size_t width,
                                    const db_snapshot_column_t *cols, unsigned long rows)
{
    scan_test_t *scan;
    scan = (scan_test_t *)user;
    scan->tables++;
    CHECK(!strcmp(name, "stream") && width == 3 && rows == 4095);
    CHECK(cols[0].type == DB_TEXT && !strcmp(cols[0].name, "v"));
    CHECK(cols[1].type == DB_DECIMAL && cols[1].precision == 6 && cols[1].scale == 2);
    CHECK(cols[2].type == DB_TIMESTAMP && cols[2].precision == 6 && cols[2].has_default);
    return DB_OK;
}

static db_status_t scan_test_row(void *user, unsigned long id, const db_batch_t *batch)
{
    scan_test_t *scan;
    const db_vector_t *v;
    scan = (scan_test_t *)user;
    scan->rows++;
    CHECK(scan->tables == 1 && batch->row_count == 1 && batch->column_count == 3);
    CHECK(id == scan->rows + 1);
    v = batch->columns;
    CHECK(v[0].valid[0] && v[0].texts[0].size == 3);
    CHECK(memcmp(v[0].texts[0].data, "r\0w", 3) == 0);
    CHECK(v[1].valid[0] && !strcmp(v[1].texts[0].data, "-42.75"));
    CHECK(!v[2].valid[0]);
    return scan->cancel ? DB_CANCELLED : DB_OK;
}

static void test_snapshot_scan_and_identity(void)
{
    char path[] = "dsadb-test-scan-XXXXXX";
    db_t *db, *loaded;
    db_stmt_t *s;
    const db_batch_t *batch;
    db_config_t config;
    scan_test_t scan;
    int i, fd;
    fd = mkstemp(path);
    CHECK(fd >= 0);
    close(fd);
    db = open_db(NULL);
    execute(db, "CREATE TABLE stream(v TEXT,p DECIMAL(6,2),ts TIMESTAMP DEFAULT NULL)");
    s = prepare(db, "INSERT INTO stream(v,p) VALUES(?,-42.75)");
    CHECK(db_bind_text(s, 1, "r\0w", 3) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
    for (i = 0; i < 12; i++) execute(db, "INSERT INTO stream SELECT * FROM stream");
    execute(db, "DELETE FROM stream WHERE ROW_ID()=1");
    s = prepare(db, "SELECT COUNT(*) FROM stream WHERE ROW_ID() BETWEEN ? AND ?");
    CHECK(db_bind_decimal(s, 1, "2.5") == DB_OK && db_bind_bigint(s, 2, "7") == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->columns[0].integers[0] == 5);
    db_reset(s);
    execute(db, "VACUUM");
    CHECK(db_bind_null(s, 2) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->columns[0].integers[0] == 0);
    db_reset(s);
    CHECK(db_bind_integer(s, 1, 4095) == DB_OK && db_bind_integer(s, 2, 4100) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->columns[0].integers[0] == 2);
    db_finalize(s);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    close_db(db);
    db_config_init(&config);
    config.memory_limit = 65536;
    CHECK(db_open_snapshot(&config, path, &loaded) == DB_LIMIT && loaded == NULL);
    memset(&scan, 0, sizeof(scan));
    CHECK(db_visit_snapshot(&config, path, "stream", scan_test_schema, scan_test_row, &scan) == DB_OK);
    CHECK(scan.tables == 1 && scan.rows == 4095);
    memset(&scan, 0, sizeof(scan));
    scan.cancel = 1;
    CHECK(db_visit_snapshot(&config, path, NULL, scan_test_schema, scan_test_row, &scan) == DB_CANCELLED);
    CHECK(scan.rows == 1);
    CHECK(db_visit_snapshot(&config, path, "absent", NULL, NULL, NULL) == DB_NOT_FOUND);
    CHECK(unlink(path) == 0);
}

static void test_schema_lifetimes(void)
{
    db_t *db;
    db_stmt_t *rows, *columns, *drop;
    const db_batch_t *b;
    db = open_db(NULL);
    execute(db, "CREATE TABLE t(k INT PRIMARY KEY)");
    execute(db, "INSERT INTO t VALUES(7)");
    rows = prepare(db, "SELECT t.* FROM t");
    columns = prepare(db, "SELECT column_name FROM information_schema.columns");
    CHECK(db_execute(rows) == DB_OK && db_next(rows, &b) == DB_ROW);
    expect_error(db, "ALTER TABLE t RENAME TO gone", DB_BUSY);
    db_reset(rows);
    execute(db, "ALTER TABLE t RENAME COLUMN k TO renamed");
    execute(db, "ALTER TABLE t RENAME TO renamed");
    CHECK(!strcmp(db_column_name(rows, 0), "k"));
    CHECK(db_execute(rows) == DB_OK && db_next(rows, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] == 7);
    db_reset(rows);
    CHECK(db_execute(columns) == DB_OK && db_next(columns, &b) == DB_ROW);
    CHECK(!strcmp(b->columns[0].texts[0].data, "renamed"));
    db_reset(columns);
    drop = prepare(db, "DROP TABLE IF EXISTS renamed");
    execute(db, "BEGIN");
    CHECK(db_execute(drop) == DB_OK);
    CHECK(db_execute(rows) == DB_STATE);
    CHECK(db_execute(columns) == DB_OK && db_next(columns, &b) == DB_DONE);
    db_reset(columns);
    execute(db, "ROLLBACK");
    CHECK(db_execute(rows) == DB_OK && db_next(rows, &b) == DB_ROW);
    db_reset(rows);
    CHECK(db_execute(drop) == DB_OK);
    CHECK(db_execute(drop) == DB_OK);
    execute(db, "CREATE TABLE renamed(other TEXT)");
    CHECK(db_execute(rows) == DB_STATE);
    CHECK(db_execute(columns) == DB_OK && db_next(columns, &b) == DB_ROW);
    CHECK(!strcmp(b->columns[0].texts[0].data, "other"));
    db_finalize(rows); db_finalize(columns); db_finalize(drop);
    close_db(db);
}

static void test_schema_allocation_failures(void)
{
    static const char *sql[] = {
        "ALTER TABLE t RENAME TO r", "ALTER TABLE t RENAME COLUMN k TO n",
        "DROP TABLE t", "TRUNCATE t RESTART IDENTITY",
        "SELECT * FROM information_schema.columns",
        "CREATE TABLE copied AS SELECT k,s,k*1.25 AS total FROM t ORDER BY k"
    };
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s, *rollback;
    db_status_t rc;
    size_t i, nth;
    for (i = 0; i < sizeof(sql)/sizeof(sql[0]); i++) {
        for (nth = 1; ; nth++) {
            CHECK(nth < 150);
            memset(&fault, 0, sizeof(fault));
            db_config_init(&config);
            config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
            db = open_db(&config);
            execute(db, "CREATE TABLE t(k INTEGER PRIMARY KEY, s TEXT DEFAULT 'quote''d')");
            execute(db, "INSERT INTO t(k) VALUES(3),(9)");
            execute(db, "BEGIN");
            rollback = prepare(db, "ROLLBACK");
            s = prepare(db, sql[i]);
            fault.calls = 0; fault.fail_at = nth;
            rc = db_execute(s);
            CHECK(rc == DB_NOMEM || rc == DB_OK);
            db_finalize(s);
            fault.calls = 0; fault.fail_at = 1;
            CHECK(db_execute(rollback) == DB_OK);
            CHECK(fault.calls == 0);
            fault.fail_at = 0;
            db_finalize(rollback);
            scalar(db, "SELECT COUNT(*) FROM t WHERE k IN(3,9)", DB_BIGINT, 2);
            close_db(db);
            CHECK(fault.blocks == 0 && fault.bytes == 0);
            if (rc == DB_OK) break;
        }
    }
}

static void test_indexed_point_reads(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *batch;
    static const long keys[] = {9, 10, -1, -1};
    db_integer_hit_t hits[4];
    long v;
    int valid;
    db=open_db(NULL);
    execute(db,"CREATE TABLE r(id BIGINT PRIMARY KEY,v INTEGER)");
    execute(db,"INSERT INTO r VALUES(9,NULL),(-1,4),(3,7)");
    s=prepare(db,"SELECT v FROM r WHERE id=?");
    CHECK(db_lookup_integers(s,NULL,0,NULL)==DB_OK);
    CHECK(db_lookup_integers(s,keys,4,hits)==DB_OK);
    CHECK(hits[0].found && !hits[0].valid && !hits[1].found);
    CHECK(hits[2].valid && hits[2].value==4 && hits[3].valid && hits[3].value==4);
    CHECK(db_next(s,&batch)==DB_DONE);
    CHECK(db_execute(s)==DB_OK);
    CHECK(db_lookup_integers(s,keys,4,hits)==DB_BUSY);
    CHECK(db_next(s,&batch)==DB_ROW && batch->columns[0].integers[0]==4);
    CHECK(db_next(s,&batch)==DB_DONE);
    CHECK(db_lookup_integer(s,9,&v,&valid)==DB_ROW && !valid);
    CHECK(db_lookup_integer(s,10,&v,&valid)==DB_DONE && !valid);
    CHECK(db_lookup_integer(s,-1,&v,&valid)==DB_ROW && valid && v==4);
    execute(db,"UPDATE r SET v=6 WHERE id=-1");
    CHECK(db_lookup_integer(s,-1,&v,&valid)==DB_ROW && valid && v==6);
    execute(db,"DELETE FROM r WHERE id=-1");
    CHECK(db_lookup_integer(s,-1,&v,&valid)==DB_DONE);
    db_finalize(s);
    s=prepare(db,"SELECT id FROM r WHERE id IN (3,?,3,NULL,2.5) OR 9=id ORDER BY ROW_ID() DESC");
    CHECK(strstr(db_explain(s),"MULTI-PROBE")!=NULL);
    CHECK(db_bind_integer(s,1,3)==DB_OK);
    CHECK(db_execute(s)==DB_OK);
    CHECK(db_next(s,&batch)==DB_ROW && batch->row_count==2);
    CHECK(!strcmp(batch->columns[0].texts[0].data,"3"));
    CHECK(!strcmp(batch->columns[0].texts[1].data,"9"));
    CHECK(db_next(s,&batch)==DB_DONE);
    db_finalize(s);
    close_db(db);
}

static void test_join_input_filters(void)
{
    db_t *db;
    db_stmt_t *s;
    db_join_stats_t stats;
    const db_batch_t *b;
    db = open_db(NULL);
    execute(db, "CREATE TABLE a(id INT PRIMARY KEY,bucket INT)");
    execute(db, "INSERT INTO a SELECT value,value%100 FROM generate_series(1,1000)");
    execute(db, "CREATE TABLE b(id INT PRIMARY KEY)");
    execute(db, "INSERT INTO b SELECT value FROM generate_series(1,50)");
    s = prepare(db, "SELECT COUNT(*) FROM a CROSS JOIN b WHERE b.id<5 AND a.bucket=?");
    CHECK(strstr(db_explain(s), "FILTER LEFT INPUT") != NULL);
    CHECK(db_bind_integer(s, 1, 7) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 40);
    CHECK(db_join_stats(s, 0, &stats) && stats.candidates == 500);
    CHECK(db_next(s, &b) == DB_DONE);
    CHECK(db_bind_null(s, 1) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 0);
    CHECK(db_join_stats(s, 0, &stats) && stats.candidates == 0);
    db_finalize(s);
    s = prepare(db, "SELECT COUNT(*) FROM a LEFT JOIN b ON a.id=b.id "
                    "WHERE a.id IN (1,1,1000,NULL)");
    CHECK(strstr(db_explain(s), "PRIMARY KEY MULTI-PROBE") != NULL);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 2);
    db_finalize(s);
    s = prepare(db, "SELECT COUNT(b.id) FROM a LEFT JOIN b ON a.id=b.id "
                    "WHERE a.id BETWEEN 49 AND 52");
    CHECK(strstr(db_explain(s), "ADAPTIVE PRIMARY KEY RANGE") != NULL);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 2);
    db_finalize(s);
    scalar(db, "SELECT COUNT(*) FROM a CROSS JOIN b WHERE a.bucket=7 OR b.id=1", DB_BIGINT, 1490);
    scalar(db, "SELECT COUNT(*) FROM a RIGHT JOIN b ON a.id=b.id WHERE a.id IS NULL", DB_BIGINT, 0);
    scalar(db, "SELECT COUNT(*) FROM b FULL JOIN a USING(id) WHERE b.id IS NULL", DB_BIGINT, 950);
    scalar(db, "SELECT COUNT(*) FROM a LEFT JOIN b USING(id) WHERE ROW_ID(a) IN (1,1,1000)", DB_BIGINT, 2);
    s = prepare(db, "EXPLAIN ANALYZE SELECT COUNT(*) FROM a CROSS JOIN b CROSS JOIN b c "
                    "WHERE a.bucket=7 AND b.id<5 AND c.id<=2");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(!strcmp(b->columns[7].texts[0].data, "2500"));
    CHECK(!strcmp(b->columns[8].texts[0].data, "2500"));
    CHECK(!strcmp(b->columns[9].texts[0].data, "3370"));
    db_finalize(s);
    scalar(db, "SELECT COUNT(*) FROM a LEFT JOIN b ON a.id=b.id CROSS JOIN b c "
               "WHERE b.id IS NULL AND c.id=1", DB_BIGINT, 950);
    scalar(db, "SELECT COUNT(*) FROM a SEMI JOIN b ON a.id=b.id WHERE a.id IN (1,1,1000)", DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM a ANTI JOIN b ON a.id=b.id WHERE a.id IN (1,1,1000)", DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM a CROSS JOIN b WHERE (a.id,b.id) IN ((1,2),(2,3))", DB_BIGINT, 2);
    s = prepare(db, "SELECT DISTINCT a.id,ROW_ID(a) AS rid FROM a LEFT JOIN b ON a.id=b.id ORDER BY rid DESC LIMIT 2");
    CHECK(strstr(db_explain(s), "ROW ID DESC") && !strstr(db_explain(s), "DISTINCT"));
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 2);
    CHECK(b->columns[0].integers[0] == 1000 && b->columns[0].integers[1] == 999);
    db_finalize(s);
    s = prepare(db, "SELECT a.id,b.id FROM a CROSS JOIN b ORDER BY ROW_ID(a) DESC,a.bucket "
                    "OFFSET 49 ROWS FETCH NEXT ? ROWS WITH TIES");
    CHECK(strstr(db_explain(s), "ROW ID DESC") != NULL);
    CHECK(db_bind_integer(s, 1, 2) == DB_OK && db_execute(s) == DB_OK);
    {
        size_t seen, i;
        seen = 0;
        while (db_next(s, &b) == DB_ROW)
            for (i = 0; i < b->row_count; i++, seen++)
                CHECK(b->columns[0].integers[i] == (seen ? 999 : 1000));
        CHECK(seen == 51);
    }
    CHECK(db_join_stats(s, 0, &stats) && stats.candidates == 100);
    CHECK(db_bind_integer(s, 1, 1) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->row_count == 1 && db_next(s, &b) == DB_DONE);
    db_finalize(s);
    s = prepare(db, "SELECT a.id FROM a CROSS JOIN b ORDER BY ROW_ID(a),b.id DESC FETCH FIRST ROW WITH TIES");
    CHECK(!strstr(db_explain(s), "ROW ID ASC"));
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 1);
    db_finalize(s);
    scalar(db, "SELECT COUNT(DISTINCT a.id) FROM a LEFT JOIN b ON a.id=b.id AND b.id<5", DB_BIGINT, 1000);
    close_db(db);
}

static void test_streamed_groups(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_sort_stats_t stats;
    size_t i;
    db = open_db(NULL);
    execute(db, "CREATE TABLE a(k INT PRIMARY KEY, name TEXT)");
    execute(db, "INSERT INTO a VALUES(9,'first'),(1,'second'),(7,NULL)");
    execute(db, "CREATE TABLE d(k INT, n INT, word TEXT)");
    execute(db, "INSERT INTO d VALUES(9,3,'b'),(9,4,'a'),(9,3,NULL),(1,8,'c')");
    for (i = 0; i < 2; i++) {
        db_set_sort_memory(db, i ? 8192 : 0);
        s = prepare(db, "SELECT ROW_ID() AS rid,MIN(name),COUNT(DISTINCT name) "
                        "FROM a GROUP BY ROW_ID() ORDER BY rid DESC FETCH FIRST ? ROWS WITH TIES");
        CHECK(strstr(db_explain(s), "SINGLE ROW GROUP") && strstr(db_explain(s), "ROW ID DESC"));
        CHECK(db_bind_integer(s, 1, 2) == DB_OK && db_execute(s) == DB_OK);
        CHECK(db_next(s, &b) == DB_ROW && b->row_count == 2);
        CHECK(!b->columns[1].valid[0] && b->columns[2].integers[0] == 0);
        CHECK(b->columns[1].texts[1].size == 6 && !memcmp(b->columns[1].texts[1].data, "second", 6));
        CHECK(b->columns[2].integers[1] == 1);
        CHECK(db_next(s, &b) == DB_DONE);
        db_group_sort_stats(s, &stats);
        CHECK(stats.method == DB_SORT_NONE && stats.input_rows == 0);
        CHECK(db_bind_integer(s, 1, 0) == DB_OK && db_execute(s) == DB_OK && db_next(s, &b) == DB_DONE);
        db_finalize(s);
        s = prepare(db, "SELECT a.k,MIN(d.word),SUM(d.n) FROM a LEFT JOIN d ON a.k=d.k "
                        "GROUP BY a.k HAVING COUNT(*)>1 ORDER BY MAX(d.n) LIMIT 1");
        CHECK(strstr(db_explain(s), "STREAM LEFT GROUP") != NULL);
        CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 1);
        CHECK(b->columns[0].integers[0] == 9 && b->columns[2].integers[0] == 10);
        CHECK(b->columns[1].texts[0].size == 1 && b->columns[1].texts[0].data[0] == 'a');
        CHECK(db_next(s, &b) == DB_DONE);
        db_finalize(s);
        scalar(db, "SELECT COUNT(DISTINCT d.n) FROM a JOIN d ON a.k=d.k WHERE a.k=9 GROUP BY a.k",
               DB_BIGINT, 2);
        CHECK(row_count(db, "SELECT a.k, d.n FROM a LEFT JOIN d ON a.k=d.k GROUP BY a.k,d.n") == 4);
        CHECK(row_count(db, "SELECT a.k FROM a RIGHT JOIN d ON a.k=d.k GROUP BY a.k") == 2);
    }
    CHECK(row_count(db, "SELECT a.*,COUNT(d.n) FROM a LEFT JOIN d ON a.k=d.k GROUP BY a.k "
                        "HAVING a.name IS NOT NULL ORDER BY a.name") == 2);
    scalar(db, "SELECT a.k FROM a GROUP BY ROW_ID(a) HAVING a.name='second'", DB_INTEGER, 1);
    scalar(db, "SELECT COUNT(*) FROM d JOIN a ON a.k=d.k GROUP BY a.k HAVING a.name='first'", DB_BIGINT, 3);
    scalar(db, "SELECT COUNT(*) FROM a LEFT JOIN d ON a.k=d.k GROUP BY ROW_ID(d) "
               "HAVING d.word IS NULL AND d.n IS NULL", DB_BIGINT, 1);
    expect_error(db, "SELECT a.name,COUNT(*) FROM a GROUP BY a.k+0", DB_TYPE);
    expect_error(db, "SELECT d.word FROM a JOIN d ON a.k=d.k GROUP BY a.k", DB_TYPE);
    expect_error(db, "SELECT x.name FROM a x CROSS JOIN a y GROUP BY y.k", DB_TYPE);
    s = prepare(db, "SELECT name,COUNT(*) FROM a GROUP BY k HAVING k IN (?,9,9) AND COUNT(*)=1 ORDER BY k");
    CHECK(strstr(db_explain(s), "MULTI-PROBE") != NULL);
    CHECK(db_bind_integer(s, 1, 1) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->row_count == 2 && b->columns[0].texts[0].size == 6);
    CHECK(db_next(s, &b) == DB_DONE);
    CHECK(db_bind_null(s, 1) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->row_count == 1 && b->columns[0].texts[0].size == 5);
    db_finalize(s);
    scalar(db, "SELECT k FROM a WHERE k BETWEEN 7 AND 9 GROUP BY k HAVING k BETWEEN 1 AND 7", DB_INTEGER, 7);
    scalar(db, "SELECT k FROM a GROUP BY k HAVING k BETWEEN 8 AND 9", DB_INTEGER, 9);
    close_db(db);
}

static void test_adaptive_key_range(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db = open_db(NULL);
    execute(db, "CREATE TABLE r(k BIGINT PRIMARY KEY, v INT)");
    execute(db, "INSERT INTO r SELECT 101-value,value FROM generate_series(1,100)");
    execute(db, "DELETE FROM r WHERE k=56");
    s = prepare(db, "SELECT COUNT(*),MIN(ROW_ID()),MAX(ROW_ID()) FROM r WHERE k BETWEEN ? AND ?");
    CHECK(db_bind_integer(s, 1, 55) == DB_OK && db_bind_integer(s, 2, 57) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] == 2 && b->columns[1].texts[0].size == 2);
    CHECK(!memcmp(b->columns[1].texts[0].data, "44", 2) && !memcmp(b->columns[2].texts[0].data, "46", 2));
    db_reset(s);
    CHECK(db_bind_integer(s, 1, DB_INTEGER_MIN) == DB_OK && db_bind_integer(s, 2, DB_INTEGER_MAX) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 99);
    CHECK(db_next(s, &b) == DB_DONE);
    CHECK(db_bind_null(s, 2) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && !b->columns[0].integers[0]);
    CHECK(!b->columns[1].valid[0]);
    db_finalize(s);
    /* Rebind both endpoints of one prepared range. The hole at 56
     * must be skipped on every execution. */
    s = prepare(db, "SELECT COUNT(*) FROM r WHERE k BETWEEN ? - 1 AND ? + 1");
    CHECK(strstr(db_explain(s), "ADAPTIVE PRIMARY KEY RANGE") != NULL);
    CHECK(db_bind_integer(s, 1, 56) == DB_OK && db_bind_integer(s, 2, 56) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 2);
    CHECK(db_next(s, &b) == DB_DONE);
    CHECK(db_bind_integer(s, 1, 3) == DB_OK && db_bind_integer(s, 2, 6) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 6);
    CHECK(db_next(s, &b) == DB_DONE);
    CHECK(db_bind_null(s, 2) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 0);
    db_finalize(s);
    scalar(db, "SELECT v FROM r WHERE k BETWEEN 55 AND 57 ORDER BY ROW_ID() DESC LIMIT 1", DB_INTEGER, 46);
    scalar(db, "SELECT COUNT(*) FROM r WHERE k BETWEEN SYMMETRIC 57 AND 55", DB_BIGINT, 2);
    scalar(db, "SELECT COUNT(*) FROM r WHERE k BETWEEN 55.5 AND 57.1", DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM r WHERE k BETWEEN 57 AND 55", DB_BIGINT, 0);
    execute(db, "BEGIN");
    execute(db, "UPDATE r SET k=56 WHERE k=1");
    CHECK(db_integrity_check(db) == DB_OK);
    scalar(db, "SELECT COUNT(*) FROM r WHERE k BETWEEN 55 AND 57", DB_BIGINT, 3);
    execute(db, "ROLLBACK");
    CHECK(db_integrity_check(db) == DB_OK);
    scalar(db, "SELECT COUNT(*) FROM r WHERE k BETWEEN 55 AND 57", DB_BIGINT, 2);
    close_db(db);
}

static int stop_after_two(void *user)
{
    size_t *calls;
    calls = (size_t *)user;
    return ++*calls == 2;
}

static void test_profile_and_interrupt(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    size_t calls;
    db = open_db(NULL);
    execute(db, "CREATE TABLE p(k BIGINT PRIMARY KEY,v INT)");
    execute(db, "INSERT INTO p SELECT value,value FROM generate_series(-100,100)");
    execute(db, "INSERT INTO p VALUES(9223372036854775807,1),(-9223372036854775808,2)");
    scalar(db, "SELECT COUNT(*) FROM p WHERE k>=9223372036854775806 AND k<=9223372036854775807",
           DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM p WHERE k BETWEEN -9223372036854775808 AND -9223372036854775807",
           DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM p WHERE -5<k AND k<5 AND v>=0", DB_BIGINT, 5);
    scalar(db, "SELECT COUNT(*) FROM p WHERE k>-1 AND k<0", DB_BIGINT, 0);
    execute(db, "BEGIN");
    CHECK(execute(db, "UPDATE p SET k=k+1000 WHERE -5<k AND k<5 AND v>=0") == 5);
    CHECK(execute(db, "DELETE FROM p WHERE k BETWEEN SYMMETRIC 1003 AND 1001") == 3);
    CHECK(db_integrity_check(db) == DB_OK);
    execute(db, "ROLLBACK");
    CHECK(db_integrity_check(db) == DB_OK);
    s = prepare(db, "EXPLAIN ANALYZE SELECT v FROM p WHERE k BETWEEN ? AND ?");
    CHECK(db_column_count(s) == 23 && !strcmp(db_column_name(s, 1), "actual_rows") &&
          !strcmp(db_column_name(s, 15), "candidate_sources") && db_column_type(s, 15) == DB_TEXT);
    CHECK(db_execute(s) == DB_STATE);
    CHECK(db_bind_integer(s, 1, -3) == DB_OK && db_bind_integer(s, 2, 4) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 1);
    CHECK(b->columns[1].type == DB_BIGINT && !strcmp(b->columns[1].texts[0].data, "8"));
    CHECK(db_next(s, &b) == DB_DONE);
    CHECK(db_bind_null(s, 2) == DB_OK && db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(!strcmp(b->columns[1].texts[0].data, "0"));
    db_finalize(s);
    s = prepare(db, "EXPLAIN ANALYZE SELECT SUM(v) FROM p");
    calls = 0; db_set_progress_handler(db, 3, stop_after_two, &calls);
    /* (Rows read from the buffer pool take other paths: other counts.) */
    if (!getenv("DSADB_EVICT_TORTURE")) CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_CANCELLED && b == NULL && calls == 2);
    else db_reset(s);
    db_set_progress_handler(db, 0, NULL, NULL);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    db_finalize(s);
    execute(db, "BEGIN");
    execute(db, "UPDATE p SET v=44 WHERE k=0");
    s = prepare(db, "UPDATE p SET v=99 WHERE v>=0");
    calls = 0; db_set_progress_handler(db, 2, stop_after_two, &calls);
    CHECK(db_execute(s) == DB_CANCELLED && db_in_transaction(db));
    db_set_progress_handler(db, 0, NULL, NULL);
    db_finalize(s);
    scalar(db, "SELECT v FROM p WHERE k=0", DB_INTEGER, 44);
    scalar(db, "SELECT v FROM p WHERE k=1", DB_INTEGER, 1);
    execute(db, "ROLLBACK");
    expect_error(db, "EXPLAIN ANALYZE DELETE FROM p", DB_SYNTAX);
    close_db(db);
}

static void test_existence_joins(void)
{
    db_t *db;
    db = open_db(NULL);
    execute(db, "CREATE TABLE a(k INTEGER)");
    execute(db, "CREATE TABLE b(k INTEGER, v INTEGER)");
    execute(db, "INSERT INTO a VALUES(1),(1),(2),(NULL)");
    execute(db, "INSERT INTO b VALUES(1,0),(1,1),(NULL,1)");
    scalar(db, "SELECT COUNT(*) FROM a SEMI JOIN b USING(k)", DB_BIGINT, 2);
    scalar(db, "SELECT COUNT(*) FROM a NATURAL LEFT ANTI JOIN b", DB_BIGINT, 2);
    scalar(db, "SELECT COUNT(*) FROM a LEFT SEMI JOIN b ON a.k=b.k AND b.v=1", DB_BIGINT, 2);
    scalar(db, "SELECT COUNT(*) FROM a ANTI JOIN b ON a.k IS NOT DISTINCT FROM b.k", DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM a SEMI JOIN b USING(k) ANTI JOIN b ON a.k=b.v", DB_BIGINT, 0);
    close_db(db);
}

static void test_ordered_values_and_tuples(void)
{
    db_t *db;
    db_stmt_t *stmt;
    const db_batch_t *batch;
    size_t i, total;
    db = open_db(NULL);
    scalar(db, "VALUES (9),(2),(5) ORDER BY column1 OFFSET 1 ROW FETCH NEXT ROW ONLY", DB_INTEGER, 5);
    scalar(db, "SELECT (NULL,2) IN ((1,9),(3,7))", DB_BOOLEAN, 0);
    scalar(db, "SELECT ROW(NULL,2) NOT IN (VALUES (1,2),(4,7))", DB_NULL, 0);
    scalar(db, "SELECT (1,2) IN ((NULL,2),(1,2))", DB_BOOLEAN, 1);
    scalar(db, "SELECT (2,NULL) > ALL (VALUES (1,8),(1,NULL))", DB_BOOLEAN, 1);
    scalar(db, "SELECT (2,1) BETWEEN SYMMETRIC (3,1) AND (2,0)", DB_BOOLEAN, 1);
    scalar(db, "SELECT 2 IN (VALUES (NULL),(2))", DB_BOOLEAN, 1);
    expect_error(db, "SELECT (1,2) IN ((1),(2))", DB_TYPE);
    stmt = prepare(db, "VALUES (2),(?),(4),(2) ORDER BY ALL FETCH FIRST ROW WITH TIES");
    CHECK(db_bind_integer(stmt,1,2)==DB_OK && db_execute(stmt)==DB_OK);
    total = 0;
    while (db_next(stmt,&batch)==DB_ROW) {
        for (i=0;i<batch->row_count;i++) CHECK(batch->columns[0].integers[i]==2);
        total += batch->row_count;
    }
    CHECK(total==3);
    CHECK(db_bind_integer(stmt,1,0)==DB_OK && db_execute(stmt)==DB_OK);
    CHECK(db_next(stmt,&batch)==DB_ROW && batch->row_count==1 && batch->columns[0].integers[0]==0);
    CHECK(db_next(stmt,&batch)==DB_DONE);
    db_finalize(stmt);
    close_db(db);
}

static void test_indexed_tuple_predicates(void)
{
    db_t *db;
    db_stmt_t *stmt;
    const db_batch_t *batch;
    db = open_db(NULL);
    execute(db, "CREATE TABLE t(id BIGINT PRIMARY KEY, tenant INTEGER)");
    execute(db, "INSERT INTO t VALUES(1,7),(2,8),(3,NULL),(4,7)");
    stmt = prepare(db, "SELECT COUNT(*) FROM t WHERE (tenant,id) IN ((?,1),(7,2),(7,1),(NULL,3))");
    CHECK(strstr(db_explain(stmt),"MULTI-PROBE")!=NULL);
    CHECK(db_bind_integer(stmt,1,7)==DB_OK && db_execute(stmt)==DB_OK);
    CHECK(db_next(stmt,&batch)==DB_ROW && batch->columns[0].integers[0]==1);
    db_finalize(stmt);
    scalar(db, "SELECT COUNT(*) FROM t WHERE (tenant,id) IS NOT DISTINCT FROM (NULL,3)", DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM t WHERE (id,tenant) BETWEEN SYMMETRIC (4,6) AND (2,9)", DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM t WHERE (id=1 AND tenant=9) OR (id IN(2,4) AND tenant=7)", DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM t a JOIN t b ON (a.id,a.tenant)=(b.id,b.tenant)", DB_BIGINT, 3);
    execute(db, "DELETE FROM t WHERE (tenant,id) IN ((7,1),(7,2))");
    scalar(db, "SELECT COUNT(DISTINCT id) FROM t", DB_BIGINT, 3);
    close_db(db);
}

static void test_create_as(void)
{
    db_t *db;
    db_config_t config;
    db_stmt_t *s, *reader;
    db_config_init(&config);
    config.batch_rows = 1;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(k INT PRIMARY KEY, label VARCHAR(3) DEFAULT 'abc', "
                "n DECIMAL(6,2), small SMALLINT, stamp TIMESTAMP(3))");
    execute(db, "INSERT INTO t(k,n) VALUES (1,1.15),(2,2.25)");
    CHECK(execute(db, "CREATE TABLE copy AS TABLE t WITH DATA") == 2);
    execute(db, "INSERT INTO copy(k) VALUES(1),(NULL)");
    scalar(db, "SELECT COUNT(*) FROM copy WHERE label IS NULL", DB_BIGINT, 2);
    expect_error(db, "INSERT INTO copy(label) VALUES('long')", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO copy(small) VALUES(32768)", DB_RANGE);
    expect_error(db, "INSERT INTO copy(n) VALUES(10000)", DB_RANGE);
    scalar(db, "SELECT datetime_precision FROM information_schema.columns "
               "WHERE table_name='copy' AND column_name='stamp'", DB_INTEGER, 3);
    CHECK(execute(db, "CREATE TABLE summary(id,tag,total) AS (SELECT t.k,t.label,SUM(c.n) "
                      "FROM t JOIN copy c ON t.k=c.k GROUP BY t.k ORDER BY t.k DESC LIMIT 1)") == 1);
    scalar(db, "SELECT id=2 AND tag='abc' AND total=2.25 FROM summary", DB_BOOLEAN, 1);
    expect_error(db, "INSERT INTO summary(tag) VALUES('long')", DB_CONSTRAINT);
    CHECK(execute(db, "CREATE TABLE empty AS SELECT 1/0 AS bad,CAST(n AS DECIMAL(5,3)) AS n "
                      "FROM t WITH NO DATA") == 0);
    CHECK(row_count(db, "TABLE empty") == 0);
    execute(db, "INSERT INTO empty(n) VALUES(1.234)");
    scalar(db, "SELECT n=1.234 FROM empty", DB_BOOLEAN, 1);
    CHECK(execute(db, "CREATE TABLE IF NOT EXISTS empty AS SELECT 1/0") == 0);
    CHECK(execute(db, "CREATE TABLE blank AS SELECT * FROM t WHERE FALSE") == 0);
    CHECK(execute(db, "CREATE TABLE v AS VALUES (NULL,1.2),(NULL,2.345)") == 2);
    execute(db, "INSERT INTO v VALUES('ok',NULL)");
    scalar(db, "SELECT COUNT(*) FROM v WHERE column2 IN (1.2,2.345)", DB_BIGINT, 2);
    expect_error(db, "CREATE TABLE bad AS SELECT k,k FROM t", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE bad(a,a) AS TABLE v", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE bad(a) AS TABLE v", DB_TYPE);
    expect_error(db, "CREATE TABLE bad AS SELECT 1 WITH NO", DB_SYNTAX);
    /* Its column is unconstrained NUMERIC: each row keeps its scale. */
    CHECK(execute(db, "CREATE TABLE wide AS VALUES (1234567890123456789012345678901234567.0),(0.001)") == 2);
    scalar(db, "SELECT COUNT(*) FROM wide WHERE column1 IN (1234567890123456789012345678901234567,0.001)",
           DB_BIGINT, 2);
    expect_error(db, "TABLE bad", DB_NOT_FOUND);

    execute(db, "BEGIN");
    execute(db, "INSERT INTO t(k) VALUES(3)");
    execute(db, "SAVEPOINT keep");
    s = prepare(db, "CREATE TABLE retry AS SELECT 10/(? - k) AS result FROM t");
    CHECK(db_parameter_count(s) == 1);
    CHECK(db_bind_integer(s, 1, 2) == DB_OK);
    CHECK(db_execute(s) == DB_RANGE && db_changes(s) == 0);
    expect_error(db, "TABLE retry", DB_NOT_FOUND);
    CHECK(db_bind_integer(s, 1, 4) == DB_OK);
    reader = prepare(db, "TABLE t");
    CHECK(db_execute(reader) == DB_OK);
    CHECK(db_execute(s) == DB_BUSY);
    db_finalize(reader);
    CHECK(db_execute(s) == DB_OK && db_changes(s) == 3);
    db_finalize(s);
    execute(db, "ROLLBACK TO keep");
    expect_error(db, "TABLE retry", DB_NOT_FOUND);
    execute(db, "COMMIT");
    CHECK(row_count(db, "TABLE t") == 3);

    s = prepare(db, "CREATE TABLE rebound AS SELECT ? AS x");
    CHECK(db_execute(s) == DB_STATE);
    CHECK(db_bind_decimal(s, 1, "1.25") == DB_OK && db_execute(s) == DB_OK);
    scalar(db, "SELECT x=1.25 FROM rebound", DB_BOOLEAN, 1);
    execute(db, "DROP TABLE rebound");
    CHECK(db_bind_text(s, 1, "hi", 2) == DB_OK && db_execute(s) == DB_OK);
    scalar(db, "SELECT x='hi' FROM rebound", DB_BOOLEAN, 1);
    db_finalize(s);
    close_db(db);
}

static void test_derived_queries(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *batch;
    db = open_db(NULL);
    execute(db, "CREATE TABLE t(k INT PRIMARY KEY, label VARCHAR(3))");
    execute(db, "INSERT INTO t VALUES(1,'a'),(2,'b'),(3,'a')");
    /* A SUM of BIGINT counts is a DECIMAL, as PostgreSQL's numeric. */
    scalar(db, "SELECT CAST(SUM(n) AS BIGINT) FROM (SELECT label, COUNT(*) AS n FROM t GROUP BY label) AS g",
           DB_BIGINT, 3);
    scalar(db, "SELECT COUNT(*) FROM t LEFT JOIN (VALUES (1),(1),(2)) v(k) USING(k)",
           DB_BIGINT, 4);
    scalar(db, "WITH t(k) AS (VALUES(2)), x AS (SELECT * FROM t) "
               "SELECT COUNT(*) FROM public.t stored JOIN x USING(k) JOIN t USING(k)", DB_BIGINT, 1);
    scalar(db, "WITH x(k) AS (VALUES(3)) SELECT a.k+b.k FROM x a CROSS JOIN "
               "(WITH x(k) AS (VALUES(10)) TABLE x) b", DB_INTEGER, 13);
    scalar(db, "WITH unused AS (SELECT 1/0) SELECT 42", DB_INTEGER, 42);
    scalar(db, "SELECT n+1 FROM (VALUES(NULL)) d(n)", DB_NULL, 0);
    CHECK(execute(db, "CREATE TABLE seq AS SELECT * FROM generate_series(1,3) WITH NO DATA") == 0);
    CHECK(execute(db, "CREATE TABLE picked AS WITH q AS (TABLE t ORDER BY k DESC LIMIT 1) TABLE q") == 1);
    expect_error(db, "INSERT INTO picked(label) VALUES('long')", DB_CONSTRAINT);
    CHECK(execute(db, "INSERT INTO picked WITH remaining AS (SELECT * FROM t WHERE k<3) TABLE remaining") == 2);
    CHECK(execute(db, "CREATE TABLE prices AS SELECT * FROM (VALUES(1.2),(3.456)) p(n)") == 2);
    scalar(db, "SELECT COUNT(*) FROM prices WHERE n IN (1.2,3.456)", DB_BIGINT, 2);
    CHECK(execute(db, "CREATE TABLE skeleton AS SELECT * FROM (SELECT 1/0 AS bad) d WITH NO DATA") == 0);
    expect_error(db, "SELECT * FROM (TABLE t)", DB_SYNTAX);
    /* A derived table may repeat a name; a reference to it is ambiguous. */
    scalar(db, "SELECT COUNT(*) FROM (SELECT * FROM (SELECT 1,2) d(x,x)) e", DB_BIGINT, 1);
    expect_error(db, "SELECT x FROM (SELECT 1,2) d(x,x)", DB_TYPE);
    expect_error(db, "SELECT ROW_ID() FROM (TABLE t) d", DB_TYPE);
    expect_error(db, "SELECT * FROM t CROSS JOIN (SELECT t.k) d", DB_NOT_FOUND);
    expect_error(db, "WITH q AS (TABLE t),q AS (TABLE t) TABLE q", DB_CONSTRAINT);
    expect_error(db, "WITH q AS (DELETE FROM t) TABLE q", DB_SYNTAX);
    expect_error(db, "TABLE q", DB_NOT_FOUND);
    expect_error(db, "SELECT * FROM (SELECT ?) d", DB_TYPE);
    s = prepare(db, "WITH x AS (SELECT k FROM t WHERE k>?) "
                    "SELECT CAST(? AS INT)+a.k+b.k+c.n FROM x a JOIN x b USING(k) "
                    "CROSS JOIN (SELECT CAST(? AS INT) AS n) c WHERE a.k<? LIMIT ?");
    CHECK(strstr(db_explain(s), "MATERIALIZE x") != NULL);
    CHECK(db_parameter_count(s) == 5);
    CHECK(db_bind_integer(s, 1, 1) == DB_OK);
    CHECK(db_bind_integer(s, 2, 100) == DB_OK);
    CHECK(db_bind_integer(s, 3, 10) == DB_OK);
    CHECK(db_bind_integer(s, 4, 3) == DB_OK);
    CHECK(db_bind_integer(s, 5, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->columns[0].integers[0] == 114);
    CHECK(db_next(s, &batch) == DB_DONE);
    execute(db, "DELETE FROM t WHERE k=2");
    CHECK(db_bind_integer(s, 3, 20) == DB_OK);
    CHECK(db_bind_integer(s, 4, 4) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_ROW);
    CHECK(batch->columns[0].integers[0] == 126);
    db_reset(s);
    CHECK(db_clear_bindings(s) == DB_OK && db_execute(s) == DB_STATE);
    db_finalize(s);
    s = prepare(db, "WITH q AS (TABLE t) TABLE q");
    execute(db, "DROP TABLE t");
    CHECK(db_execute(s) == DB_STATE);
    db_finalize(s);
    close_db(db);
}

static void test_subqueries(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *batch;
    db = open_db(NULL);
    execute(db, "CREATE TABLE seen AS SELECT (SELECT COUNT(*) FROM information_schema.tables "
                "WHERE table_name='seen') AS n");
    scalar(db, "TABLE seen", DB_BIGINT, 0);
    execute(db, "CREATE TABLE t(k INT PRIMARY KEY, label VARCHAR(4))");
    execute(db, "INSERT INTO t VALUES(1,'one'),(2,'two'),(3,NULL)");
    scalar(db, "SELECT (SELECT MAX(k) FROM t)+1", DB_INTEGER, 4);
    scalar(db, "SELECT (SELECT k FROM t WHERE FALSE)", DB_NULL, 0);
    scalar(db, "SELECT (SELECT label FROM t WHERE k=2)='two'", DB_BOOLEAN, 1);
    scalar(db, "SELECT CASE WHEN FALSE THEN (TABLE seen) ELSE (SELECT 10) END", DB_BIGINT, 10);
    scalar(db, "SELECT COALESCE(7,(SELECT k FROM t))", DB_INTEGER, 7);
    scalar(db, "SELECT EXISTS(SELECT 1/0,1/0 FROM t ORDER BY k)", DB_BOOLEAN, 1);
    scalar(db, "SELECT NOT EXISTS(TABLE t OFFSET 3)", DB_BOOLEAN, 1);
    scalar(db, "SELECT EXISTS(SELECT COUNT(*) FROM t WHERE FALSE)", DB_BOOLEAN, 1);
    scalar(db, "SELECT EXISTS(SELECT k FROM t LIMIT 0)", DB_BOOLEAN, 0);
    scalar(db, "WITH q AS (SELECT label FROM t) SELECT 'one' IN (TABLE q)", DB_BOOLEAN, 1);
    scalar(db, "SELECT 'absent' NOT IN (SELECT label FROM t)", DB_NULL, 0);
    scalar(db, "SELECT NULL IN (SELECT k FROM t WHERE FALSE)", DB_BOOLEAN, 0);
    scalar(db, "SELECT NULL >= ALL (SELECT k FROM t LIMIT 0)", DB_BOOLEAN, 1);
    scalar(db, "SELECT 2.0 = SOME (SELECT k FROM t)", DB_BOOLEAN, 1);
    scalar(db, "SELECT 2 <> ALL (SELECT k FROM t)", DB_BOOLEAN, 0);
    scalar(db, "SELECT 4 > ALL (SELECT k FROM t)", DB_BOOLEAN, 1);
    scalar(db, "SELECT 1 >= ALL (SELECT k FROM t)", DB_BOOLEAN, 0);
    scalar(db, "SELECT 3 <= ANY (SELECT k FROM t)", DB_BOOLEAN, 1);
    scalar(db, "SELECT 3 < ANY (SELECT k FROM t)", DB_BOOLEAN, 0);
    scalar(db, "SELECT 'one' = ALL (SELECT label FROM t)", DB_BOOLEAN, 0);
    scalar(db, "SELECT 'one' <> ALL (SELECT label FROM t WHERE k>1)", DB_NULL, 0);
    scalar(db, "SELECT COUNT(*) FROM t WHERE k>(SELECT MIN(k) FROM t)", DB_BIGINT, 2);
    scalar(db, "WITH q AS (TABLE t) SELECT COUNT(*) FROM q WHERE k IN "
               "(SELECT k FROM q WHERE label IS NOT NULL)", DB_BIGINT, 2);
    expect_error(db, "SELECT (TABLE t)", DB_TYPE);
    expect_error(db, "SELECT (SELECT k FROM t)", DB_CONSTRAINT);
    expect_error(db, "SELECT 'x' IN (SELECT k FROM t)", DB_TYPE);
    /* An outer reference is typed when the outer query binds it. */
    scalar(db, "SELECT SUM((SELECT t.k * 10)) FROM t", DB_BIGINT, 60);
    CHECK(row_count(db, "SELECT (SELECT CAST(t.k AS BIGINT)) FROM t") == row_count(db, "SELECT k FROM t"));
    CHECK(execute(db, "CREATE TABLE tags AS SELECT (SELECT label FROM t WHERE k=1) AS tag") == 1);
    expect_error(db, "INSERT INTO tags VALUES('abcde')", DB_CONSTRAINT);
    CHECK(execute(db, "INSERT INTO t VALUES ((SELECT MAX(k)+1 FROM t),'four')") == 1);
    CHECK(execute(db, "UPDATE t SET label=(SELECT label FROM t WHERE k=1) "
                      "WHERE k IN (SELECT k FROM t WHERE k>2)") == 2);
    expect_error(db, "UPDATE t SET label=CASE WHEN k=1 THEN 'x' ELSE (SELECT label FROM t) END",
                 DB_CONSTRAINT);
    scalar(db, "SELECT COUNT(*) FROM t WHERE label='one'", DB_BIGINT, 3);
    CHECK(execute(db, "DELETE FROM t WHERE k=(SELECT MAX(k) FROM t)") == 1);
    s = prepare(db, "SELECT (SELECT k FROM t WHERE k>?) WHERE EXISTS(SELECT 1 FROM t WHERE k=?)");
    CHECK(db_parameter_count(s) == 2);
    CHECK(db_bind_integer(s, 1, 0) == DB_OK && db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &batch) == DB_CONSTRAINT);
    CHECK(db_bind_integer(s, 1, 2) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &batch) == DB_ROW && batch->columns[0].integers[0] == 3);
    CHECK(db_next(s, &batch) == DB_DONE);
    CHECK(db_bind_integer(s, 2, 4) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &batch) == DB_DONE);
    db_finalize(s);
    close_db(db);
}

static void test_query_probes(void)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db = open_db(NULL);
    execute(db, "CREATE TABLE t(k INT PRIMARY KEY,v INT)");
    execute(db, "INSERT INTO t VALUES(5,2),(2,1),(3,2),(1,3)");
    execute(db, "DELETE FROM t WHERE k=3");
    execute(db, "CREATE TABLE keys(x DECIMAL(5,1))");
    execute(db, "INSERT INTO keys VALUES(5),(2),(5),(NULL),(2.5)");
    scalar(db, "SELECT COUNT(*) FROM t WHERE k IN (TABLE keys)", DB_BIGINT, 2);
    scalar(db, "SELECT k FROM t WHERE k IN (TABLE keys) ORDER BY ROW_ID() DESC LIMIT 1 OFFSET 1",
           DB_INTEGER, 5);
    scalar(db, "SELECT k FROM t WHERE k = ANY (TABLE keys) AND v=1", DB_INTEGER, 2);
    scalar(db, "SELECT k FROM t WHERE (SELECT MAX(x) FROM keys)=k", DB_INTEGER, 5);
    scalar(db, "SELECT COUNT(*) FROM t WHERE k=(SELECT x FROM keys WHERE FALSE)", DB_BIGINT, 0);
    scalar(db, "SELECT COUNT(*) FROM t WHERE ROW_ID() IN (TABLE keys)", DB_BIGINT, 1);
    scalar(db, "SELECT COUNT(*) FROM t WHERE k NOT IN (TABLE keys)", DB_BIGINT, 0);
    scalar(db, "SELECT COUNT(*) FROM t WHERE k IN (TABLE keys) OR k=1", DB_BIGINT, 3);
    scalar(db, "SELECT COUNT(*) FROM t a JOIN t b ON a.k=b.k WHERE a.k IN (TABLE keys)", DB_BIGINT, 2);
    scalar(db, "SELECT COUNT(*) FROM t a CROSS JOIN t b WHERE ROW_ID(b) IN (TABLE keys)", DB_BIGINT, 3);
    CHECK(row_count(db, "SELECT k FROM t GROUP BY k HAVING k IN (TABLE keys)") == 2);
    CHECK(row_count(db, "SELECT k FROM t WHERE k=(TABLE keys) LIMIT 0") == 0);
    expect_error(db, "SELECT k FROM t WHERE k=(TABLE keys)", DB_CONSTRAINT);
    execute(db, "BEGIN");
    CHECK(execute(db, "UPDATE t SET v=7 WHERE k IN (TABLE keys) AND v=2") == 1);
    CHECK(execute(db, "DELETE FROM t WHERE ROW_ID() IN (TABLE keys)") == 1);
    execute(db, "ROLLBACK");
    CHECK(db_integrity_check(db) == DB_OK);
    s = prepare(db, "EXPLAIN ANALYZE SELECT k FROM t WHERE k IN "
                    "(SELECT value FROM generate_series(1,?))");
    CHECK(strstr(db_explain(s), "PRIMARY KEY SUBQUERY") != NULL);
    CHECK(db_bind_integer(s, 1, 2) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && !strcmp(b->columns[1].texts[0].data, "2"));
    CHECK(b->columns[13].type == DB_TEXT && !strcmp(b->columns[13].texts[0].data, "row slots"));
    CHECK(!strcmp(b->columns[14].texts[0].data, "2"));
    CHECK(db_bind_integer(s, 1, 8) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && !strcmp(b->columns[1].texts[0].data, "3"));
    CHECK(!strcmp(b->columns[13].texts[0].data, "scan"));
    CHECK(db_bind_integer(s, 1, 1) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && !strcmp(b->columns[1].texts[0].data, "1"));
    CHECK(!strcmp(b->columns[14].texts[0].data, "1"));
    db_finalize(s);
    close_db(db);
}

static void test_set_queries(void)
{
    db_t *db;
    db_config_t config;
    db_stmt_t *s;
    const db_batch_t *b;
    db_config_init(&config);
    config.batch_rows = 2;
    db = open_db(&config);
    CHECK(row_count(db, "(SELECT 1)") == 1);
    CHECK(row_count(db, "VALUES (1),(1),(NULL) UNION SELECT NULL") == 2);
    CHECK(row_count(db, "VALUES (1),(1),(NULL) UNION ALL SELECT NULL") == 4);
    CHECK(row_count(db, "VALUES (1),(1),(NULL),(NULL) INTERSECT DISTINCT VALUES(NULL),(1),(1)") == 2);
    CHECK(row_count(db, "VALUES (1),(1),(NULL),(NULL) INTERSECT ALL VALUES(NULL),(1),(1)") == 3);
    CHECK(row_count(db, "VALUES (1),(1),(NULL),(NULL) EXCEPT VALUES(NULL)") == 1);
    CHECK(row_count(db, "VALUES (1),(1),(NULL),(NULL) EXCEPT ALL VALUES(NULL)") == 3);
    CHECK(row_count(db, "SELECT 1 UNION SELECT 2 INTERSECT SELECT 3") == 1);
    CHECK(row_count(db, "(SELECT 1 UNION SELECT 2) INTERSECT SELECT 3") == 0);
    CHECK(row_count(db, "SELECT 1 EXCEPT SELECT 1 UNION ALL SELECT 1") == 1);
    CHECK(row_count(db, "SELECT 1, NULL UNION SELECT 1.00,NULL UNION ALL SELECT 2.0,NULL") == 2);
    CHECK(row_count(db, "SELECT DATE '2024-01-02' UNION SELECT TIMESTAMP '2024-01-02 00:00:00'") == 1);
    scalar(db, "SELECT 3 AS k UNION ALL SELECT 2 UNION ALL SELECT 1 ORDER BY k LIMIT 1 OFFSET 1",
           DB_INTEGER, 2);
    scalar(db, "SELECT 1 UNION ALL SELECT 1/0 LIMIT 1", DB_INTEGER, 1);
    scalar(db, "SELECT 2 IN (VALUES(1) UNION SELECT 2)", DB_BOOLEAN, 1);
    scalar(db, "SELECT 3 > ALL (VALUES(1) UNION SELECT 2)", DB_BOOLEAN, 1);
    scalar(db, "WITH a(x) AS (SELECT 2 UNION ALL SELECT 3), b AS (TABLE a UNION TABLE a) "
               "SELECT SUM(x) FROM b", DB_BIGINT, 5);
    scalar(db, "SELECT SUM(x) FROM ((VALUES(4),(5) ORDER BY 1 DESC LIMIT 1) "
               "UNION ALL (SELECT 1 UNION SELECT 2 ORDER BY 1 LIMIT 1)) s(x)", DB_BIGINT, 6);
    execute(db, "CREATE TABLE t AS SELECT 1 AS k,'a' AS v UNION ALL SELECT 2,'b'");
    CHECK(execute(db, "INSERT INTO t VALUES (3,'c') UNION SELECT 4,'d'") == 2);
    CHECK(row_count(db, "SELECT * EXCEPT(v) FROM t EXCEPT SELECT 1") == 3);
    CHECK(row_count(db, "SELECT * FROM t EXCEPT (SELECT * FROM t LIMIT 2)") == 2);
    CHECK(row_count(db, "TABLE t INTERSECT ALL TABLE t") == 4);
    expect_error(db, "SELECT 1 UNION SELECT 2,3", DB_TYPE);
    expect_error(db, "SELECT 1 UNION SELECT 'two'", DB_TYPE);
    expect_error(db, "SELECT 1 UNION", DB_SYNTAX);
    expect_error(db, "SELECT 1 ORDER BY 1 UNION SELECT 2", DB_SYNTAX);
    expect_error(db, "SELECT 1 AS x UNION SELECT 2 AS y ORDER BY y", DB_TYPE);
    expect_error(db, "CREATE TABLE bad AS SELECT 1 AS x UNION ALL SELECT 1/0", DB_RANGE);
    expect_error(db, "TABLE bad", DB_NOT_FOUND);
    s = prepare(db, "SELECT ? AS x UNION SELECT ? ORDER BY x LIMIT ?");
    CHECK(db_parameter_count(s) == 3 && !strcmp(db_column_name(s, 0), "x"));
    CHECK(db_execute(s) == DB_STATE);
    CHECK(db_bind_integer(s, 1, 3) == DB_OK && db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_bind_integer(s, 3, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 1);
    db_reset(s);
    CHECK(db_bind_text(s, 2, "a", 1) == DB_OK && db_execute(s) == DB_TYPE);
    CHECK(db_bind_text(s, 1, "b", 1) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->columns[0].type == DB_TEXT);
    CHECK(b->columns[0].texts[0].size == 1 && b->columns[0].texts[0].data[0] == 'a');
    db_finalize(s);
    s = prepare(db, "TABLE t UNION ALL TABLE t");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    db_reset(s);
    execute(db, "DELETE FROM t WHERE k=1");
    db_finalize(s);
    db_set_sort_memory(db, 1);
    CHECK(row_count(db, "TABLE t UNION ALL TABLE t ORDER BY v FETCH FIRST ROW WITH TIES") == 2);
    close_db(db);
}

static int stop_window(void *user)
{
    return ++*(size_t *)user >= 3;
}

static void check_text(const db_vector_t *v, size_t row, const char *expected)
{
    CHECK(v->valid[row] && v->texts[row].size == strlen(expected));
    CHECK(!memcmp(v->texts[row].data, expected, strlen(expected)));
}

static void test_window_functions(void)
{
    const char *sql[] = {
        "SELECT id, ROW_NUMBER() OVER (PARTITION BY s ORDER BY id DESC), "
        "SUM(id) OVER (ORDER BY id ROWS 2 PRECEDING) FROM t ORDER BY id LIMIT 5",
        "SELECT s, MIN(s) OVER (ORDER BY id ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING), "
        "LAG(s, 2, 'x') OVER (ORDER BY id) FROM t",
        "SELECT id, AVG(id) OVER (ORDER BY id RANGE BETWEEN 3 PRECEDING AND CURRENT ROW EXCLUDE TIES) "
        "FROM t QUALIFY id % 2 = 0",
        "SELECT s, COUNT(*), RANK() OVER (ORDER BY COUNT(*) DESC), SUM(COUNT(*)) OVER () FROM t GROUP BY s",
        "SELECT DISTINCT UPPER(s) || 'n' FROM t QUALIFY NTILE(3) OVER (ORDER BY id) = 2 ORDER BY 1",
        "SELECT id, FIRST_VALUE(s) IGNORE NULLS OVER w, NTH_VALUE(id, 2) OVER w, CUME_DIST() OVER w "
        "FROM t WINDOW w AS (ORDER BY id / 3 GROUPS BETWEEN 1 PRECEDING AND 1 FOLLOWING)",
        "SELECT id FROM t ORDER BY PERCENT_RANK() OVER (ORDER BY s, id) DESC FETCH FIRST 2 ROWS WITH TIES"
    };
    db_config_t config;
    fault_allocator_t fault;
    db_t *db, *reader;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t i, nth, before, failures, calls, rows;
    char text[64];
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    config.batch_rows = 2;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, s TEXT)");
    for (i = 0; i < 30; i++) {
        sprintf(text, "INSERT INTO t VALUES (%lu,%s)", (unsigned long)i,
                i % 5 == 4 ? "NULL" : i % 3 ? "'row'" : "'other'");
        execute(db, text);
    }
    failures = 0;
    for (i = 0; i < sizeof(sql)/sizeof(sql[0]); i++) {
        if (i + 2 == sizeof(sql)/sizeof(sql[0])) {
            db_set_sort_memory(db, 1);
            CHECK(db_set_temp_directory(db, ".") == DB_OK);
        }
        for (nth = 1; nth < 400; nth++) {
            before = fault.bytes;
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            if (status == DB_OK) {
                do { status = db_next(s, &b); } while (status == DB_ROW);
            }
            fault.fail_at = 0;
            CHECK(status == DB_NOMEM || status == DB_DONE);
            if (s && status == DB_NOMEM) {
                CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
            }
            db_finalize(s);
            CHECK(before == fault.bytes);
            if (status == DB_DONE && fault.calls < nth) break;
            failures++;
        }
        CHECK(nth < 400);
    }
    db_set_sort_memory(db, 0);

    /* Computed text survives across result batches without an output sort. */
    s = prepare(db, "SELECT s || '-' || UPPER(s), ROW_NUMBER() OVER (ORDER BY id DESC) FROM t WHERE s IS NOT NULL");
    CHECK(db_execute(s) == DB_OK);
    rows = 0;
    while ((status = db_next(s, &b)) == DB_ROW) {
        for (i = 0; i < b->row_count; i++, rows++) {
            CHECK(b->columns[1].type == DB_BIGINT);
            check_text(&b->columns[0], i, b->columns[0].texts[i].size == 7 ? "row-ROW" : "other-OTHER");
        }
    }
    CHECK(status == DB_DONE && rows == 24);
    db_finalize(s);

    /* Parameters in frames, offsets and LIMIT; rebinding changes the result. */
    s = prepare(db, "SELECT id, SUM(id) OVER (ORDER BY id ROWS BETWEEN ? PRECEDING AND CURRENT ROW) AS w, "
                    "LAG(id, ?) OVER (ORDER BY id) FROM t ORDER BY id DESC LIMIT ?");
    CHECK(db_parameter_count(s) == 3);
    CHECK(db_bind_integer(s, 1, 2) == DB_OK && db_bind_integer(s, 2, 3) == DB_OK);
    CHECK(db_bind_integer(s, 3, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 1);
    CHECK(b->columns[0].integers[0] == 29 && b->columns[1].integers[0] == 27 + 28 + 29);
    CHECK(b->columns[2].type == DB_INTEGER && b->columns[2].integers[0] == 26);
    db_reset(s);
    CHECK(db_bind_integer(s, 1, 0) == DB_OK && db_bind_integer(s, 2, 0) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[1].integers[0] == 29 && b->columns[2].integers[0] == 29);
    db_reset(s);
    CHECK(db_bind_integer(s, 1, -1) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_RANGE);
    CHECK(db_bind_text(s, 1, "a", 1) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_TYPE);
    CHECK(db_bind_integer(s, 1, 1) == DB_OK && db_bind_text(s, 2, "a", 1) == DB_OK);
    CHECK(db_execute(s) == DB_TYPE);
    db_finalize(s);

    /* The progress handler interrupts window evaluation and a retry succeeds. */
    execute(db, "CREATE TABLE big AS SELECT value AS k, value % 7 AS g FROM generate_series(1, 400)");
    s = prepare(db, "SELECT k, SUM(k) OVER (PARTITION BY g ORDER BY k ROWS BETWEEN 3 PRECEDING AND 3 FOLLOWING) FROM big");
    calls = 0;
    db_set_progress_handler(db, 50, stop_window, &calls);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_CANCELLED);
    db_set_progress_handler(db, 0, NULL, NULL);
    CHECK(db_execute(s) == DB_OK);
    rows = 0;
    while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
    CHECK(status == DB_DONE && rows == 400);
    db_finalize(s);
    s = prepare(db, "EXPLAIN SELECT k, RANK() OVER (ORDER BY g) FROM big QUALIFY k < 3 ORDER BY 2");
    CHECK(strstr(db_explain(s), "WINDOW SORT | QUALIFY | SORT") != NULL);
    db_finalize(s);
    s = prepare(db, "EXPLAIN SELECT COUNT(*) OVER () FROM big");
    CHECK(strstr(db_explain(s), "| WINDOW") != NULL && !strstr(db_explain(s), "WINDOW SORT"));
    db_finalize(s);

    /* Nested statements, writes and CREATE TABLE AS can use windows. */
    scalar(db, "WITH r AS (SELECT k, ROW_NUMBER() OVER (PARTITION BY g ORDER BY k DESC) AS n FROM big) "
               "SELECT SUM(k) FROM r WHERE n = 1", DB_BIGINT, 394 + 395 + 396 + 397 + 398 + 399 + 400);
    execute(db, "CREATE TABLE ranks AS SELECT g, k, DENSE_RANK() OVER (ORDER BY g) AS r FROM big WHERE k < 20");
    s = prepare(db, "SELECT MAX(r) FROM ranks");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].type == DB_BIGINT);
    check_text(&b->columns[0], 0, "7");
    db_finalize(s);
    CHECK(execute(db, "INSERT INTO ranks SELECT g, k, NTILE(2) OVER (ORDER BY k) FROM big WHERE k > 396") == 4);
    scalar(db, "SELECT COUNT(*) FROM ranks", DB_BIGINT, 23);
    scalar(db, "SELECT k FROM big QUALIFY LEAD(k) OVER (ORDER BY k) IS NULL", DB_INTEGER, 400);
    scalar(db, "SELECT (SELECT MAX(r) FROM (SELECT RANK() OVER (ORDER BY g) AS r FROM big) x) > 300",
           DB_BOOLEAN, 1);
    scalar(db, "SELECT EXISTS (SELECT k FROM big QUALIFY ROW_NUMBER() OVER () > 400)", DB_BOOLEAN, 0);
    expect_error(db, "UPDATE big SET k = ROW_NUMBER() OVER ()", DB_TYPE);
    expect_error(db, "SELECT k FROM big HAVING RANK() OVER () > 1", DB_TYPE);
    expect_error(db, "SELECT SUM(k) OVER w FROM big WINDOW w AS (w)", DB_LIMIT);
    expect_error(db, "SELECT SUM(k) OVER w FROM big WINDOW w AS (v), v AS (w)", DB_LIMIT);

    /* A paged snapshot reader buffers its transient TEXT. */
    execute(db, "DROP TABLE big");
    execute(db, "DROP TABLE ranks");
    for (i = 30; i < 600; i++) {
        sprintf(text, "INSERT INTO t VALUES (%lu,'value %03lu')", (unsigned long)i, (unsigned long)(i % 97));
        execute(db, text);
    }
    CHECK(db_save_snapshot(db, "window-test.snap") == DB_OK);
    db_config_init(&config);
    config.memory_limit = 1024 * 1024;
    CHECK(db_open_snapshot_reader(&config, "window-test.snap", &reader) == DB_OK);
    diagnostic_db = reader;
    s = prepare(reader, "SELECT id, FIRST_VALUE(s) OVER (ORDER BY id ROWS 3 PRECEDING), "
                        "MAX(s) OVER (PARTITION BY id % 4), LAST_VALUE(s) IGNORE NULLS OVER (ORDER BY id) "
                        "FROM t ORDER BY id DESC");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] == 599);
    check_text(&b->columns[1], 0, "value 014");
    check_text(&b->columns[2], 0, "value 096");
    check_text(&b->columns[3], 0, "value 017");
    rows = b->row_count;
    while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
    CHECK(status == DB_DONE && rows == 600);
    db_finalize(s);
    CHECK(db_close(reader) == DB_OK);
    diagnostic_db = db;
    CHECK(remove("window-test.snap") == 0);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("window query allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_recursive_queries(void)
{
    const char *sql[] = {
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 20) SELECT SUM(n) FROM r",
        "WITH RECURSIVE reach(n) AS (SELECT 1 UNION SELECT e.b FROM e JOIN reach ON e.a = reach.n) "
        "SELECT n FROM reach ORDER BY n",
        "WITH RECURSIVE p(n, s) AS (SELECT a, 'x' FROM e WHERE a = 1 UNION ALL "
        "SELECT e.b, p.s || 'y' FROM p, e WHERE e.a = p.n AND CHAR_LENGTH(p.s) < 6) SELECT COUNT(*), MAX(s) FROM p",
        "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c LIMIT 9 OFFSET 2) SELECT x FROM c",
        /* Read a round at a time while a LIMIT asks for rows, and a
         * reference to the query inside a derived table of its arm. */
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r) SELECT n FROM r WHERE n > 2 LIMIT 5",
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION SELECT n % 4 + 1 FROM r) SELECT n FROM r LIMIT 9",
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL (SELECT n + 1 FROM (SELECT n FROM r) y WHERE n < 6)) "
        "SELECT SUM(n) FROM r"
    };
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    db_memory_stats_t before_stats, after_stats;
    size_t i, nth, before, failures, calls, rows;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    config.batch_rows = 2;
    db = open_db(&config);
    execute(db, "CREATE TABLE e(a INT, b INT)");
    execute(db, "INSERT INTO e VALUES (1,2),(2,3),(3,1),(3,4),(4,4),(5,6)");
    failures = 0;
    for (i = 0; i < sizeof(sql)/sizeof(sql[0]); i++) {
        for (nth = 1; nth < 400; nth++) {
            before = fault.bytes;
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            if (status == DB_OK) {
                do { status = db_next(s, &b); } while (status == DB_ROW);
            }
            fault.fail_at = 0;
            CHECK(status == DB_NOMEM || status == DB_DONE);
            if (s && status == DB_NOMEM) {
                CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
            }
            db_finalize(s);
            CHECK(before == fault.bytes);
            if (status == DB_DONE && fault.calls < nth) break;
            failures++;
        }
        CHECK(nth < 400);
    }
    scalar(db, sql[0], DB_BIGINT, 210);
    CHECK(row_count(db, sql[1]) == 4);
    CHECK(row_count(db, sql[3]) == 9);
    CHECK(row_count(db, sql[4]) == 5);
    CHECK(row_count(db, sql[5]) == 4);
    scalar(db, sql[6], DB_BIGINT, 21);
    scalar(db, "WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c LIMIT 0) SELECT COUNT(*) FROM c",
           DB_BIGINT, 0);

    /* Parameters reach both terms; a reset discards the materialized rows. */
    expect_error(db, "WITH RECURSIVE r(n) AS (SELECT ? UNION ALL SELECT n FROM r) SELECT n FROM r", DB_TYPE);
    s = prepare(db, "WITH RECURSIVE r(n) AS (SELECT CAST(? AS INT) UNION ALL SELECT n + ? FROM r WHERE n < ?) "
                    "SELECT COUNT(*), SUM(n) FROM r");
    CHECK(db_parameter_count(s) == 3);
    CHECK(db_bind_integer(s, 1, 1) == DB_OK && db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_bind_integer(s, 3, 100) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] == 100 && b->columns[1].integers[0] == 5050);
    db_reset(s);
    CHECK(db_bind_integer(s, 2, 10) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] == 11 && b->columns[1].integers[0] == 561);
    db_reset(s);
    CHECK(db_bind_bigint(s, 2, "1") == DB_OK && db_execute(s) == DB_TYPE);
    db_finalize(s);

    /* Runaway recursion stops at the budget and leaves the handle usable. */
    db_memory_stats(db, &before_stats);
    expect_error(db, "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r) SELECT COUNT(*) FROM r",
                 DB_LIMIT);
    db_memory_stats(db, &after_stats);
    CHECK(before_stats.used == after_stats.used);
    s = prepare(db, "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 5000) "
                    "SELECT n FROM r");
    calls = 0;
    db_set_progress_handler(db, 100, stop_window, &calls);
    CHECK(db_execute(s) == DB_CANCELLED);
    db_set_progress_handler(db, 0, NULL, NULL);
    CHECK(db_execute(s) == DB_OK);
    rows = 0;
    while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
    CHECK(status == DB_DONE && rows == 5000);
    db_finalize(s);
    s = prepare(db, "EXPLAIN WITH RECURSIVE r(n) AS (SELECT 1 UNION SELECT n FROM r) SELECT * FROM r");
    CHECK(strstr(db_explain(s), "MATERIALIZE r [RECURSIVE SET QUERY") != NULL);
    db_finalize(s);
    execute(db, "CREATE TABLE series AS WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 30) "
                "SELECT n FROM r");
    CHECK(execute(db, "INSERT INTO series WITH RECURSIVE r(n) AS (SELECT 31 UNION ALL SELECT n + 1 FROM r "
                      "WHERE n < 40) SELECT n FROM r") == 10);
    scalar(db, "SELECT COUNT(*) FROM series", DB_BIGINT, 40);
    scalar(db, "SELECT COUNT(*) FROM series a, series b WHERE a.n = b.n", DB_BIGINT, 40);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("recursive query allocation failures checked: %lu\n", (unsigned long)failures);
}

static double double_cell(const db_batch_t *b, size_t column, size_t row)
{
    CHECK(b->columns[column].type == DB_DOUBLE && b->columns[column].valid[row]);
    return strtod(b->columns[column].texts[row].data, NULL);
}

static void double_scalar(db_t *db, const char *sql, double expected)
{
    db_stmt_t *s;
    const db_batch_t *b;
    s = prepare(db, sql);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(double_cell(b, 0, 0) == expected);
    db_finalize(s);
}

static void test_double_precision(void)
{
    char dir[] = "dsadb-test-double-XXXXXX", path[96];
    volatile double zero;
    double value, previous, sum;
    db_config_t config;
    db_t *db, *copy;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t i, rows;
    zero = 0.0;
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    config.batch_rows = 16;
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE d(id INT PRIMARY KEY, x DOUBLE PRECISION, y FLOAT DEFAULT -1.5e0, r REAL)");
    s = prepare(db, "INSERT INTO d(id, x, r) VALUES (?, ?, ?)");
    sum = 0;
    for (i = 0; i < 300; i++) {
        value = (double)i * 0.1 - 7.25;
        if (i == 7) value = 0.1 + 0.2;
        if (i == 8) value = 1e-300;
        if (i == 9) value = -1.7976931348623157e308;
        sum += value;
        CHECK(db_bind_integer(s, 1, (long)i) == DB_OK && db_bind_double(s, 2, value) == DB_OK);
        CHECK(db_bind_double(s, 3, value / 3.0) == DB_OK && db_execute(s) == DB_OK);
    }
    CHECK(db_bind_double(s, 2, HUGE_VAL) == DB_RANGE);
    CHECK(db_bind_double(s, 2, zero / zero) == DB_RANGE);
    db_finalize(s);
    /* The text view converts back to the stored bits exactly. */
    double_scalar(db, "SELECT x FROM d WHERE id = 7", 0.1 + 0.2);
    double_scalar(db, "SELECT x FROM d WHERE id = 8", 1e-300);
    double_scalar(db, "SELECT y FROM d WHERE id = 8", -1.5);
    double_scalar(db, "SELECT r FROM d WHERE id = 100", (100 * 0.1 - 7.25) / 3.0);
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    double_scalar(db, "SELECT x FROM d WHERE id = 9", -1.7976931348623157e308);
    double_scalar(db, "SELECT r FROM d WHERE id = 7", (0.1 + 0.2) / 3.0);
    execute(db, "CHECKPOINT");
    execute(db, "UPDATE d SET y = x * 2 WHERE id < 5");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    double_scalar(db, "SELECT y FROM d WHERE id = 4", (4 * 0.1 - 7.25) * 2);
    /* External sorts, DISTINCT and grouping carry DOUBLE cells through runs. */
    db_set_sort_memory(db, 1);
    CHECK(db_set_temp_directory(db, ".") == DB_OK);
    s = prepare(db, "SELECT x FROM d ORDER BY x DESC");
    CHECK(db_execute(s) == DB_OK);
    rows = 0;
    previous = HUGE_VAL;
    while ((status = db_next(s, &b)) == DB_ROW) {
        for (i = 0; i < b->row_count; i++, rows++) {
            value = double_cell(b, 0, i);
            CHECK(value <= previous);
            previous = value;
        }
    }
    CHECK(status == DB_DONE && rows == 300);
    db_finalize(s);
    CHECK(row_count(db, "SELECT DISTINCT ROUND(x) FROM d WHERE id >= 10 ORDER BY 1") == 30);
    CHECK(row_count(db, "SELECT ROUND(x), COUNT(*) FROM d WHERE id >= 10 GROUP BY 1") == 30);
    double_scalar(db, "SELECT COUNT(DISTINCT x) * 1e0 FROM d", 300.0);
    db_set_sort_memory(db, 0);
    /* Snapshots copy DOUBLE cells; the paged reader decodes them on demand. */
    sprintf(path, "%s.snap", dir);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    CHECK(db_open_snapshot(&config, path, &copy) == DB_OK);
    diagnostic_db = copy;
    double_scalar(copy, "SELECT x FROM d WHERE id = 7", 0.1 + 0.2);
    CHECK(db_close(copy) == DB_OK);
    CHECK(db_open_snapshot_reader(&config, path, &copy) == DB_OK);
    diagnostic_db = copy;
    double_scalar(copy, "SELECT MIN(x) FROM d", -1.7976931348623157e308);
    double_scalar(copy, "SELECT y FROM d WHERE id = 299", -1.5);
    CHECK(db_close(copy) == DB_OK);
    CHECK(remove(path) == 0);
    diagnostic_db = db;
    /* SQL text always uses a full stop, whatever the C locale says. */
    if (setlocale(LC_NUMERIC, "de_DE.UTF-8") || setlocale(LC_NUMERIC, "de_DE")) {
        s = prepare(db, "SELECT CAST(1.5e0 AS TEXT), CAST('2.5' AS DOUBLE) * 2");
        CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
        check_text(&b->columns[0], 0, "1.5");
        check_text(&b->columns[1], 0, "5");
        db_finalize(s);
        setlocale(LC_NUMERIC, "C");
    }
    expect_error(db, "SELECT x FROM d WHERE x = 'a'", DB_TYPE);
    expect_error(db, "INSERT INTO d(id, x) VALUES (1000, 'text')", DB_TYPE);
    CHECK(execute(db, "INSERT INTO d(id, x) VALUES (1000, 2)") == 1);
    double_scalar(db, "SELECT x FROM d WHERE id = 1000", 2.0);
    expect_error(db, "UPDATE d SET id = x WHERE id = 1000", DB_CONSTRAINT);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
}


/* Each statement is all or nothing: RETURNING and CHECK run before the
 * change is published, so a failure anywhere leaves the table unchanged. */
static void test_returning_and_checks(void)
{
    const char *sql[] = {
        "INSERT INTO r(id, name, qty) VALUES (10, 'tenth', 3), (11, 'eleventh', 4) "
        "RETURNING id, upper(name) || '!', qty * 2, ROW_ID()",
        "UPDATE r SET qty = qty + 1, name = name || '+' WHERE id >= 2 RETURNING *",
        "INSERT INTO r(id, name, qty) VALUES (1, 'one', 5), (12, 'twelve', 6) "
        "ON CONFLICT (id) DO UPDATE SET qty = excluded.qty + r.qty RETURNING id, name, qty",
        "DELETE FROM r WHERE qty = 2 OR id = 3 RETURNING name, (SELECT COUNT(*) FROM r) AS before"
    };
    const char *failing[] = {
        "INSERT INTO r(id, name, qty) VALUES (20, 'ok', 1), (21, 'zero', 0)",
        "UPDATE r SET qty = qty - 10",
        "INSERT INTO r(id, name, qty) VALUES (1, 'x', 1) ON CONFLICT (id) DO UPDATE SET qty = -1",
        "INSERT INTO r(id, name, qty) VALUES (22, '', 1) ON CONFLICT (id) DO NOTHING",
        "UPDATE r SET qty = qty + 1 RETURNING qty / (qty - qty)",
        "DELETE FROM r RETURNING CAST(name AS INTEGER)"
    };
    char dir[] = "dsadb-test-check-XXXXXX", path[128];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db, *copy;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t i, nth, before, failures, rows, calls;
    long total;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    config.batch_rows = 3;
    db = open_db(&config);
    execute(db, "CREATE TABLE r(id INT PRIMARY KEY, name TEXT NOT NULL CHECK (CHAR_LENGTH(name) > 0), "
                "qty INT CONSTRAINT qty_positive CHECK (qty > 0), note TEXT DEFAULT 'n', "
                "CONSTRAINT bounded CHECK (qty < 100 OR note IS NULL))");
    execute(db, "INSERT INTO r(id, name, qty) VALUES (1, 'a', 1), (2, 'b', 2), (3, 'c', 3)");
    failures = 0;
    for (i = 0; i < sizeof(sql)/sizeof(sql[0]); i++) {
        /* Warm the journal's capacity so rollback returns every byte. */
        execute(db, "BEGIN");
        CHECK(row_count(db, sql[i]) == 2);
        execute(db, "ROLLBACK");
        for (nth = 1; nth < 400; nth++) {
            before = fault.bytes;
            execute(db, "BEGIN");
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            rows = 0;
            if (status == DB_OK) {
                while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
            }
            fault.fail_at = 0;
            CHECK(status == DB_NOMEM || status == DB_DONE);
            CHECK(status == DB_NOMEM || rows == 2);
            db_finalize(s);
            execute(db, "ROLLBACK");
            CHECK(before == fault.bytes);
            scalar(db, "SELECT SUM(qty) * 100 + COUNT(*) FROM r", DB_BIGINT, 603);
            if (status == DB_DONE && fault.calls < nth) break;
            failures++;
        }
        CHECK(nth < 400);
    }
    for (i = 0; i < sizeof(failing)/sizeof(failing[0]); i++) {
        expect_error(db, failing[i], i < 4 ? DB_CONSTRAINT : i == 4 ? DB_RANGE : DB_TYPE);
        scalar(db, "SELECT SUM(qty) * 100 + COUNT(*) FROM r", DB_BIGINT, 603);
    }
    /* Error text names the constraint; NOT NULL still precedes CHECK. */
    expect_error(db, "UPDATE r SET qty = 0", DB_CONSTRAINT);
    CHECK(strcmp(db_last_error(db)->message,
                 "new row for relation \"r\" violates check constraint \"qty_positive\"") == 0);
    CHECK(strcmp(db_last_error_field(db, 'n'), "qty_positive") == 0);
    CHECK(strcmp(db_last_error_field(db, 't'), "r") == 0);
    CHECK(strcmp(db_last_error_field(db, 's'), "public") == 0);
    CHECK(db_last_error_field(db, 'c') == NULL);
    CHECK(!strncmp(db_last_error_field(db, 'D'), "Failing row contains (", 22));
    expect_error(db, "UPDATE r SET name = ''", DB_CONSTRAINT);
    CHECK(strstr(db_last_error(db)->message, "violates check constraint \"r_name_check\"") != NULL);
    expect_error(db, "UPDATE r SET qty = 200", DB_CONSTRAINT);
    CHECK(strstr(db_last_error(db)->message, "violates check constraint \"bounded\"") != NULL);
    expect_error(db, "UPDATE r SET name = NULL", DB_CONSTRAINT);
    CHECK(strcmp(db_last_error(db)->message,
                 "null value in column \"name\" of relation \"r\" violates not-null constraint") == 0);
    CHECK(strcmp(db_last_error_field(db, 'c'), "name") == 0);
    CHECK(strcmp(db_last_error(db)->sqlstate, "23502") == 0);
    CHECK(execute(db, "UPDATE r SET qty = 200, note = NULL WHERE id = 1") == 1);

    /* Rows arrive in batches of three and keep their text until reset. */
    s = prepare(db, "INSERT INTO r(id, name, qty) SELECT id + 100, name || '-copy', LEAST(qty, 9) FROM r "
                    "RETURNING name, id");
    CHECK(db_column_count(s) == 2 && strcmp(db_column_name(s, 0), "name") == 0);
    CHECK(strstr(db_explain(s), "CHECK | RETURNING") != NULL);
    CHECK(db_execute(s) == DB_OK && db_changes(s) == 3);
    CHECK(db_next(s, &b) == DB_ROW && b->row_count == 3);
    CHECK(db_bind_integer(s, 1, 1) == DB_BUSY);
    execute(db, "INSERT INTO r(id, name, qty) VALUES (500, 'writer', 5)");
    check_text(&b->columns[0], 0, "a-copy");
    CHECK(db_next(s, &b) == DB_DONE);
    db_finalize(s);
    s = prepare(db, "DELETE FROM r WHERE id >= 100 RETURNING id, name");
    CHECK(db_execute(s) == DB_OK);
    rows = 0; total = 0;
    while ((status = db_next(s, &b)) == DB_ROW) {
        for (i = 0; i < b->row_count; i++) total += b->columns[0].integers[i];
        rows += b->row_count;
    }
    CHECK(status == DB_DONE && rows == 4 && total == 101 + 102 + 103 + 500);
    db_finalize(s);

    /* Parameters feed both the written row and the returned list. */
    s = prepare(db, "INSERT INTO r(id, name, qty) VALUES (?, ?, ?) RETURNING qty * ?, name");
    CHECK(db_parameter_count(s) == 4);
    CHECK(db_bind_integer(s, 1, 30) == DB_OK && db_bind_text(s, 2, "p", 1) == DB_OK);
    CHECK(db_bind_integer(s, 3, 7) == DB_OK && db_bind_integer(s, 4, 3) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] == 21);
    check_text(&b->columns[1], 0, "p");
    db_reset(s);
    CHECK(db_bind_integer(s, 1, 31) == DB_OK && db_bind_integer(s, 3, 0) == DB_OK);
    CHECK(db_execute(s) == DB_CONSTRAINT);
    CHECK(db_bind_integer(s, 3, 2) == DB_OK && db_bind_bigint(s, 4, "5") == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].type == DB_BIGINT);
    check_text(&b->columns[0], 0, "10");
    db_finalize(s);

    /* Rolled-back rows were still returned; cancellation stops the fetch. */
    execute(db, "BEGIN");
    CHECK(row_count(db, "DELETE FROM r WHERE id >= 30 RETURNING id") == 2);
    execute(db, "ROLLBACK");
    scalar(db, "SELECT COUNT(*) FROM r WHERE id >= 30", DB_BIGINT, 2);
    s = prepare(db, "UPDATE r SET qty = qty + 1 RETURNING id");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    db_cancel(s);
    CHECK(db_next(s, &b) == DB_CANCELLED);
    db_finalize(s);
    s = prepare(db, "INSERT INTO r(id, name, qty) SELECT id + 1000, name, 1 FROM r RETURNING id");
    calls = 0;
    db_set_progress_handler(db, 1, stop_window, &calls);
    CHECK(db_execute(s) == DB_CANCELLED);
    db_set_progress_handler(db, 0, NULL, NULL);
    db_finalize(s);
    scalar(db, "SELECT COUNT(*) FROM r WHERE id >= 1000", DB_BIGINT, 0);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* Constraints persist through the WAL, checkpoints and snapshots. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE p(k INT PRIMARY KEY, v INT CHECK (v BETWEEN 1 AND 9), CHECK (k <> v))");
    CHECK(row_count(db, "INSERT INTO p VALUES (1, 2), (2, 3) RETURNING *") == 2);
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    expect_error(db, "INSERT INTO p VALUES (3, 3)", DB_CONSTRAINT);
    CHECK(strstr(db_last_error(db)->message, "violates check constraint \"p_check\"") != NULL);
    execute(db, "CHECKPOINT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    expect_error(db, "UPDATE p SET v = 10", DB_CONSTRAINT);
    CHECK(strstr(db_last_error(db)->message, "violates check constraint \"p_v_check\"") != NULL);
    expect_error(db, "ALTER TABLE p RENAME COLUMN v TO w", DB_CONSTRAINT);
    execute(db, "ALTER TABLE p RENAME TO q");
    sprintf(path, "%s.snap", dir);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    CHECK(db_open_snapshot(&config, path, &copy) == DB_OK);
    diagnostic_db = copy;
    expect_error(copy, "INSERT INTO q VALUES (5, 0)", DB_CONSTRAINT);
    CHECK(row_count(copy, "SELECT * FROM information_schema.check_constraints") == 2);
    CHECK(db_close(copy) == DB_OK);
    CHECK(db_open_snapshot_reader(&config, path, &copy) == DB_OK);
    diagnostic_db = copy;
    CHECK(row_count(copy, "SELECT * FROM information_schema.table_constraints "
                          "WHERE constraint_type = 'CHECK'") == 2);
    CHECK(db_close(copy) == DB_OK);
    CHECK(remove(path) == 0);
    diagnostic_db = db;
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);

    /* Definitions are validated when the table is created. */
    db = open_db(NULL);
    expect_error(db, "CREATE TABLE bad(a INT CHECK (a))", DB_TYPE);
    expect_error(db, "CREATE TABLE bad(a INT CHECK (a > ?))", DB_TYPE);
    expect_error(db, "CREATE TABLE bad(a INT CHECK (a > (SELECT CAST(? AS INTEGER))))", DB_TYPE);
    expect_error(db, "CREATE TABLE bad(a INT CHECK (bad.a > 1))", DB_TYPE);
    expect_error(db, "CREATE TABLE bad(a INT CHECK (ROW_ID() > 1))", DB_TYPE);
    expect_error(db, "CREATE TABLE bad(a INT, CONSTRAINT c CHECK (a > 1), CONSTRAINT c CHECK (a < 5))",
                 DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE bad(a INT CHECK (missing > 1))", DB_NOT_FOUND);
    expect_error(db, "SELECT 1 FROM bad", DB_NOT_FOUND);
    execute(db, "CREATE TABLE ok(a INT CHECK (a > 0), CHECK (a < 10), CONSTRAINT ok_check1 CHECK (a <> 5))");
    CHECK(row_count(db, "SELECT constraint_name FROM information_schema.check_constraints "
                        "WHERE constraint_name IN ('ok_a_check', 'ok_a_check1', 'ok_check1')") == 3);
    expect_error(db, "INSERT INTO ok VALUES (5)", DB_CONSTRAINT);
    expect_error(db, "UPDATE ok SET a = 1 RETURNING SUM(a)", DB_TYPE);
    expect_error(db, "DELETE FROM ok RETURNING RANK() OVER (ORDER BY a)", DB_TYPE);
    CHECK(execute(db, "INSERT INTO ok VALUES (NULL)") == 1);
    close_db(db);
    printf("RETURNING and CHECK allocation failures checked: %lu\n", (unsigned long)failures);
}

/* Correlated subqueries re-run when their outer values change and keep
 * returned TEXT alive for the enclosing batch. */
static void test_correlated_subqueries(void)
{
    const char *sql[] = {
        "SELECT id, (SELECT label FROM u WHERE u.t_id = t.id ORDER BY x DESC LIMIT 1) FROM t",
        "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id AND u.x > t.a)",
        "SELECT g, (SELECT COUNT(*) FROM t AS t2 WHERE t2.g = t.g) FROM t GROUP BY g",
        "SELECT id FROM t WHERE a > (SELECT AVG(x) FROM u WHERE u.label = t.g) ORDER BY id"
    };
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t i, j, nth, before, failures, rows, calls, expected[4];
    char text[64];
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    config.batch_rows = 2;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, a INT, g TEXT)");
    execute(db, "CREATE TABLE u(k INT PRIMARY KEY, t_id INT, x INT, label TEXT)");
    execute(db, "INSERT INTO t VALUES (1, 5, 'red'), (2, 50, 'blue'), (3, 7, 'red'), (4, NULL, NULL), (5, 9, 'green')");
    execute(db, "INSERT INTO u VALUES (1, 1, 3, 'red'), (2, 1, 8, 'blue'), (3, 3, 9, 'red'), "
                "(4, 2, 4, 'green'), (5, NULL, 6, NULL), (6, 3, 1, 'blue'), (7, 9, 2, 'red')");
    for (i = 0; i < sizeof(sql)/sizeof(sql[0]); i++) expected[i] = row_count(db, sql[i]);
    CHECK(expected[0] == 5 && expected[1] == 2 && expected[2] == 4 && expected[3] == 4);
    failures = 0;
    for (i = 0; i < sizeof(sql)/sizeof(sql[0]); i++) {
        for (nth = 1; nth < 600; nth++) {
            before = fault.bytes;
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            rows = 0;
            if (status == DB_OK) {
                while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
            }
            fault.fail_at = 0;
            CHECK(status == DB_NOMEM || (status == DB_DONE && rows == expected[i]));
            if (s && status == DB_NOMEM) {
                rows = 0;
                CHECK(db_execute(s) == DB_OK);
                while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
                CHECK(status == DB_DONE && rows == expected[i]);
                status = DB_NOMEM;
            }
            db_finalize(s);
            CHECK(before == fault.bytes);
            if (status == DB_DONE && fault.calls < nth) break;
            failures++;
        }
        CHECK(nth < 600);
    }

    /* Text from a re-executed subquery stays valid across the batch. */
    s = prepare(db, "SELECT id, (SELECT label FROM u WHERE u.t_id = t.id ORDER BY x DESC LIMIT 1) "
                    "FROM t ORDER BY id");
    CHECK(strstr(db_explain(s), "SEARCH USING AUTOMATIC INDEX") != NULL);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 2);
    check_text(&b->columns[1], 0, "blue");
    CHECK(!b->columns[1].valid[1] || b->columns[1].texts[1].size == 5);
    CHECK(db_next(s, &b) == DB_ROW);
    check_text(&b->columns[1], 0, "red");
    db_finalize(s);

    /* Parameters mix with outer references; reruns see new table contents. */
    s = prepare(db, "SELECT COUNT(*) FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id AND u.x > ?)");
    CHECK(db_parameter_count(s) == 1);
    for (j = 0; j < 3; j++) {
        CHECK(db_bind_integer(s, 1, (long)(j * 4)) == DB_OK);
        CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
        CHECK(b->columns[0].integers[0] == (j == 0 ? 3 : j == 1 ? 2 : 1));
        db_reset(s);
    }
    execute(db, "INSERT INTO u VALUES (8, 5, 100, 'green')");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 2);
    db_finalize(s);
    CHECK(execute(db, "UPDATE t SET a = (SELECT SUM(x) FROM u WHERE u.t_id = t.id) "
                      "WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id)") == 4);
    scalar(db, "SELECT SUM(a) FROM t", DB_BIGINT, 11 + 4 + 10 + 100);
    CHECK(row_count(db, "DELETE FROM u WHERE x < (SELECT a FROM t WHERE t.id = u.t_id) RETURNING k") == 4);
    scalar(db, "SELECT COUNT(*) FROM u", DB_BIGINT, 4);

    /* Two levels: the middle query forwards the outer name. */
    s = prepare(db, "SELECT id, (SELECT COUNT(*) FROM u WHERE EXISTS "
                    "(SELECT 1 FROM t AS t2 WHERE t2.id = u.t_id AND t2.g = t.g)) FROM t ORDER BY id");
    CHECK(db_execute(s) == DB_OK);
    rows = 0;
    while ((status = db_next(s, &b)) == DB_ROW) {
        for (j = 0; j < b->row_count; j++, rows++) {
            sprintf(text, "%ld", b->columns[1].integers[j]);
            CHECK(strcmp(text, rows == 1 || rows == 4 ? "1" : "0") == 0);
        }
    }
    CHECK(status == DB_DONE && rows == 5);
    db_finalize(s);

    /* A progress handler stops a long correlated scan. */
    s = prepare(db, "SELECT id FROM t WHERE (SELECT COUNT(*) FROM u AS a, u AS b WHERE a.t_id = t.id) >= 0");
    calls = 0;
    db_set_progress_handler(db, 1, stop_window, &calls);
    CHECK(db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_CANCELLED);
    db_set_progress_handler(db, 0, NULL, NULL);
    CHECK(db_execute(s) == DB_OK);
    rows = 0;
    while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
    CHECK(status == DB_DONE && rows == 5);
    db_finalize(s);

    /* A derived table reads the queries around its FROM clause (7.6), never
     * the FROM items beside it unless LATERAL; set-operation arms read the
     * queries around the compound. */
    CHECK(row_count(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM (SELECT * FROM u WHERE u.t_id = t.id) d)") ==
          row_count(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id)"));
    CHECK(row_count(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u, (SELECT t.id AS k) d WHERE u.t_id = d.k)") ==
          row_count(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id)"));
    expect_error(db, "SELECT id FROM t, (SELECT * FROM u WHERE u.t_id = t.id) d", DB_NOT_FOUND);
    expect_error(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u, (SELECT u.t_id AS k) d)", DB_NOT_FOUND);
    CHECK(row_count(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id "
                        "UNION SELECT 1 FROM u WHERE u.x = t.a)") ==
          row_count(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id OR u.x = t.a)"));
    CHECK(row_count(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id "
                        "INTERSECT SELECT 1 FROM u WHERE u.x = t.a)") ==
          row_count(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id) "
                        "AND EXISTS (SELECT 1 FROM u WHERE u.x = t.a)"));
    expect_error(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id "
                     "UNION SELECT 1 FROM u WHERE u.x = t.nothing)", DB_NOT_FOUND);
    CHECK(row_count(db, "SELECT (SELECT t.a), (SELECT t.a + 1) FROM t") == row_count(db, "SELECT * FROM t"));
    expect_error(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.label = t.a)", DB_TYPE);
    expect_error(db, "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.nothing)", DB_NOT_FOUND);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("correlated subquery allocation failures checked: %lu\n", (unsigned long)failures);
}

/* An omitted INTEGER or BIGINT primary key continues after the largest key
 * the table has stored; the mark survives deletes, rollback and reopen. */
static void test_generated_keys(void)
{
    char dir[] = "dsadb-test-keys-XXXXXX", path[128];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE k(id INTEGER PRIMARY KEY, name TEXT NOT NULL)");
    CHECK(execute(db, "INSERT INTO k(name) VALUES ('a'), ('b')") == 2);
    scalar(db, "SELECT MAX(id) FROM k", DB_INTEGER, 2);
    failures = 0;
    for (nth = 1; nth < 200; nth++) {
        before = fault.bytes;
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, "INSERT INTO k(name) SELECT name || 'x' FROM k RETURNING id", &s);
        if (status == DB_OK) status = db_execute(s);
        while (status == DB_OK || status == DB_ROW) status = db_next(s, &b);
        fault.fail_at = 0;
        CHECK(status == DB_NOMEM || status == DB_DONE);
        db_finalize(s);
        if (status == DB_DONE) break;
        CHECK(before == fault.bytes);
        scalar(db, "SELECT COUNT(*) FROM k", DB_BIGINT, 2);
        failures++;
    }
    CHECK(nth < 200);
    scalar(db, "SELECT SUM(id) FROM k", DB_BIGINT, 1 + 2 + 3 + 4);
    CHECK(execute(db, "DELETE FROM k WHERE id >= 3") == 2);
    execute(db, "BEGIN");
    CHECK(execute(db, "INSERT INTO k(name) VALUES ('rolled back')") == 1);
    scalar(db, "SELECT id FROM k WHERE name = 'rolled back'", DB_INTEGER, 5);
    execute(db, "ROLLBACK");
    /* Like a sequence, the mark is not rolled back. */
    CHECK(execute(db, "INSERT INTO k(name) VALUES ('c')") == 1);
    scalar(db, "SELECT id FROM k WHERE name = 'c'", DB_INTEGER, 6);
    CHECK(execute(db, "UPDATE k SET id = 40 WHERE name = 'c'") == 1);
    CHECK(execute(db, "INSERT INTO k(name) VALUES ('d') ON CONFLICT (id) DO NOTHING") == 1);
    scalar(db, "SELECT id FROM k WHERE name = 'd'", DB_INTEGER, 41);
    scalar(db, "SELECT CHAR_LENGTH(ANY_VALUE(name)) FROM k WHERE id < 3", DB_INTEGER, 1);
    execute(db, "CREATE TABLE small(id INTEGER PRIMARY KEY, v INT)");
    execute(db, "INSERT INTO small VALUES (-7, 1), (2147483647, 2)");
    expect_error(db, "INSERT INTO small(v) VALUES (3)", DB_RANGE);
    CHECK(execute(db, "DELETE FROM small WHERE v = 2") == 1);
    expect_error(db, "INSERT INTO small(v) VALUES (3)", DB_RANGE);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* The mark is rebuilt from stored keys by WAL replay and checkpoints. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE w(id BIGINT PRIMARY KEY, v INT DEFAULT 1)");
    execute(db, "INSERT INTO w VALUES (5000000000, 1)");
    CHECK(execute(db, "INSERT INTO w DEFAULT VALUES") == 1);
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(execute(db, "INSERT INTO w DEFAULT VALUES") == 1);
    s = prepare(db, "SELECT CAST(MAX(id) AS TEXT) FROM w");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    check_text(&b->columns[0], 0, "5000000002");
    db_finalize(s);
    execute(db, "CHECKPOINT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(row_count(db, "INSERT INTO w(v) VALUES (9) RETURNING id") == 1);
    scalar(db, "SELECT COUNT(*) FROM w WHERE id > 5000000000", DB_BIGINT, 3);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("generated key allocation failures checked: %lu\n", (unsigned long)failures);
}

/* Grouping sets run one arm per set; later arms mirror the first arm's
 * parameter values. */
static void test_grouping_sets(void)
{
    const char *sql[] = {
        "SELECT g, h, SUM(v), GROUPING(g, h) FROM p GROUP BY ROLLUP(g, h)",
        "SELECT g, COUNT(DISTINCT h) FROM p WHERE v > 0 GROUP BY CUBE(g, h) HAVING COUNT(*) > 0",
        "SELECT g, MIN(h) FROM p GROUP BY GROUPING SETS ((g), (), (g, h)) ORDER BY 1, 2"
    };
    size_t expected[3];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t i, nth, before, failures, rows;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    config.batch_rows = 2;
    db = open_db(&config);
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY, g TEXT, h TEXT, v INT)");
    execute(db, "INSERT INTO p VALUES (1,'a','x',10),(2,'a','y',20),(3,'b','x',30),(4,NULL,'y',NULL)");
    for (i = 0; i < 3; i++) expected[i] = row_count(db, sql[i]);
    CHECK(expected[0] == 8 && expected[1] == 8 && expected[2] == 8);
    failures = 0;
    for (i = 0; i < 3; i++) {
        for (nth = 1; nth < 2000; nth++) {
            before = fault.bytes;
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            rows = 0;
            if (status == DB_OK) {
                while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
            }
            fault.fail_at = 0;
            CHECK(status == DB_NOMEM || (status == DB_DONE && rows == expected[i]));
            db_finalize(s);
            CHECK(before == fault.bytes);
            if (status == DB_DONE && fault.calls < nth) break;
            failures++;
        }
        CHECK(nth < 2000);
    }
    s = prepare(db, "SELECT g, SUM(v) + ? FROM p WHERE v > ? GROUP BY ROLLUP(g) ORDER BY 1");
    CHECK(db_parameter_count(s) == 2);
    CHECK(strstr(db_explain(s), "GROUPING SET") != NULL);
    CHECK(db_bind_integer(s, 1, 1000) == DB_OK && db_bind_integer(s, 2, 15) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 2);
    CHECK(!b->columns[0].valid[0] && b->columns[1].integers[0] == 1050);
    CHECK(b->columns[1].integers[1] == 1020);
    db_reset(s);
    CHECK(db_bind_integer(s, 2, 25) == DB_OK && db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->columns[1].integers[0] == 1030);
    db_finalize(s);
    scalar(db, "SELECT COUNT(*) FROM (SELECT g FROM p GROUP BY CUBE(g, h, v)) AS c", DB_BIGINT, 26);
    CHECK(row_count(db, "SELECT g FROM p GROUP BY ROLLUP(g) HAVING GROUPING(g) = 1") == 1);
    expect_error(db, "SELECT SUM(GROUPING(g)) FROM p GROUP BY ROLLUP(g)", DB_TYPE);
    expect_error(db, "SELECT GROUPING(v) FROM p GROUP BY ROLLUP(g)", DB_TYPE);
    expect_error(db, "SELECT GROUPING(g) FROM p", DB_TYPE);
    expect_error(db, "SELECT g FROM p GROUP BY ROLLUP(g) UNION SELECT h FROM p", DB_SYNTAX);
    expect_error(db, "SELECT g, RANK() OVER (ORDER BY g) FROM p GROUP BY ROLLUP(g)", DB_SYNTAX);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("grouping set allocation failures checked: %lu\n", (unsigned long)failures);
}

/* Views store their query and are expanded where they are read. */
static void test_views(void)
{
    char dir[] = "dsadb-test-views-XXXXXX", path[128];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db, *copy;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t nth, before, failures, rows;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE emp(id INT PRIMARY KEY, name TEXT, dept TEXT, salary INT)");
    execute(db, "INSERT INTO emp VALUES (1,'ann','eng',100),(2,'bob','eng',80),(3,'cy','ops',70)");
    /* The journal keeps its capacity: grow it before measuring. */
    execute(db, "CREATE VIEW warm AS SELECT 1 AS x");
    execute(db, "DROP VIEW warm");
    failures = 0;
    for (nth = 1; nth < 500; nth++) {
        before = fault.bytes;
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, "CREATE VIEW pay(dept, total) AS SELECT dept, SUM(salary) FROM emp GROUP BY dept", &s);
        if (status == DB_OK) status = db_execute(s);
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        if (status == DB_OK) break;
        CHECK(before == fault.bytes);
        failures++;
    }
    CHECK(nth < 500);
    for (nth = 1; nth < 500; nth++) {
        before = fault.bytes;
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, "SELECT p.dept, p.total, e.name FROM pay p JOIN emp e ON e.dept = p.dept "
                                "WHERE p.total > ?", &s);
        if (status == DB_OK) status = db_bind_integer(s, 1, 100);
        if (status == DB_OK) status = db_execute(s);
        rows = 0;
        while (status == DB_OK || status == DB_ROW) {
            status = db_next(s, &b);
            if (status == DB_ROW) rows += b->row_count;
        }
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || (status == DB_DONE && rows == 2));
        if (status == DB_DONE && fault.calls < nth) break;
        CHECK(before == fault.bytes);
        failures++;
    }
    CHECK(nth < 500);
    /* Transactions undo view creation and removal. */
    execute(db, "BEGIN");
    execute(db, "CREATE VIEW ops AS SELECT name FROM emp WHERE dept = 'ops'");
    CHECK(row_count(db, "SELECT * FROM ops") == 1);
    execute(db, "DROP VIEW pay");
    expect_error(db, "SELECT * FROM pay", DB_NOT_FOUND);
    execute(db, "ROLLBACK");
    expect_error(db, "SELECT * FROM ops", DB_NOT_FOUND);
    CHECK(row_count(db, "SELECT * FROM pay") == 2);
    expect_error(db, "INSERT INTO pay VALUES ('x', 1)", DB_CONSTRAINT);
    expect_error(db, "TRUNCATE pay", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE pay RENAME COLUMN total TO sum", DB_CONSTRAINT);
    execute(db, "CREATE VIEW v2 AS SELECT * FROM emp WITH CHECK OPTION");
    execute(db, "DROP VIEW v2");
    expect_error(db, "CREATE VIEW v2 AS SELECT dept FROM emp GROUP BY dept WITH CHECK OPTION", DB_CONSTRAINT);
    expect_error(db, "CREATE VIEW v2 AS SELECT * FROM emp WITH CHECK", DB_SYNTAX);
    expect_error(db, "CREATE VIEW v2(a) AS SELECT id, name FROM emp", DB_TYPE);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* Definitions survive WAL replay, checkpoints, snapshots and paged reads. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE t(k INT PRIMARY KEY, v TEXT)");
    execute(db, "INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c')");
    execute(db, "CREATE VIEW odd AS SELECT k, upper(v) AS big FROM t WHERE k % 2 = 1");
    execute(db, "CREATE VIEW odd_count AS SELECT COUNT(*) AS n FROM odd");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT n FROM odd_count", DB_BIGINT, 2);
    execute(db, "CHECKPOINT");
    execute(db, "INSERT INTO t VALUES (5, 'e')");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT n FROM odd_count", DB_BIGINT, 3);
    s = prepare(db, "SELECT big FROM odd WHERE k = 5");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    check_text(&b->columns[0], 0, "E");
    db_finalize(s);
    sprintf(path, "%s.snap", dir);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    CHECK(db_open_snapshot(&config, path, &copy) == DB_OK);
    diagnostic_db = copy;
    scalar(copy, "SELECT n FROM odd_count", DB_BIGINT, 3);
    CHECK(db_close(copy) == DB_OK);
    CHECK(db_open_snapshot_reader(&config, path, &copy) == DB_OK);
    diagnostic_db = copy;
    scalar(copy, "SELECT COUNT(*) FROM odd WHERE big > 'A'", DB_BIGINT, 2);
    CHECK(row_count(copy, "SELECT * FROM information_schema.views") == 2);
    CHECK(db_close(copy) == DB_OK);
    CHECK(remove(path) == 0);
    diagnostic_db = db;
    /* A view whose base table changed reports it when read. */
    execute(db, "DROP TABLE t");
    expect_error(db, "SELECT * FROM odd", DB_NOT_FOUND);
    execute(db, "CREATE TABLE t(k INT PRIMARY KEY, v INT)");
    expect_error(db, "SELECT * FROM odd", DB_TYPE);
    execute(db, "DROP VIEW odd_count");
    execute(db, "DROP VIEW odd");
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("view allocation failures checked: %lu\n", (unsigned long)failures);
}

/* ADD, DROP and ALTER COLUMN rebuild or edit the table under the journal:
 * failures leave it unchanged, prepared statements must be prepared again,
 * and the WAL replays the change. */
static void test_alter_columns(void)
{
    const char *sql[] = {
        "ALTER TABLE t ADD COLUMN note VARCHAR(8) DEFAULT 'none'",
        "ALTER TABLE t DROP COLUMN qty",
        "ALTER TABLE t ALTER COLUMN name SET DEFAULT 'anon'"
    };
    char dir[] = "dsadb-test-alter-XXXXXX", path[128];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db, *copy;
    db_stmt_t *s, *old;
    const db_batch_t *b;
    db_status_t status;
    size_t i, nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, name TEXT, qty INT)");
    execute(db, "INSERT INTO t VALUES (1, 'apple', 3), (2, 'pear', NULL), (3, 'fig', 9)");
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE t ADD COLUMN warm INT");
    execute(db, "ROLLBACK");
    failures = 0;
    for (i = 0; i < 3; i++) {
        for (nth = 1; nth < 300; nth++) {
            before = fault.bytes;
            execute(db, "BEGIN");
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            execute(db, "ROLLBACK");
            CHECK(before == fault.bytes);
            scalar(db, "SELECT COUNT(*) FROM t WHERE name IS NOT NULL", DB_BIGINT, 3);
            if (status == DB_OK) break;
            failures++;
        }
        CHECK(nth < 300);
    }
    old = prepare(db, "SELECT * FROM t");
    for (i = 0; i < 3; i++) execute(db, sql[i]);
    CHECK(db_execute(old) == DB_STATE);
    db_finalize(old);
    s = prepare(db, "SELECT id, name, note FROM t ORDER BY id");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 3);
    check_text(&b->columns[2], 0, "none");
    db_finalize(s);
    CHECK(execute(db, "INSERT INTO t(id) VALUES (4)") == 1);
    s = prepare(db, "SELECT name FROM t WHERE id = 4");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    check_text(&b->columns[0], 0, "anon");
    db_finalize(s);
    expect_error(db, "INSERT INTO t(id, note) VALUES (5, 'too long note')", DB_CONSTRAINT);
    expect_error(db, "SELECT qty FROM t", DB_NOT_FOUND);
    /* The primary key goes with its column, as in PostgreSQL. */
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE t DROP COLUMN id");
    execute(db, "ROLLBACK");
    expect_error(db, "ALTER TABLE t ADD COLUMN must INT NOT NULL", DB_CONSTRAINT);
    /* A column constraint is added after the column: a second key fails it. */
    expect_error(db, "ALTER TABLE t ADD COLUMN bad INT PRIMARY KEY", DB_CONSTRAINT);
    CHECK(strcmp(db_last_error(db)->sqlstate, "42P16") == 0);
    expect_error(db, "SELECT bad FROM t", DB_NOT_FOUND);
    expect_error(db, "ALTER TABLE t ALTER COLUMN missing SET NOT NULL", DB_NOT_FOUND);
    execute(db, "INSERT INTO t(id, name, note) VALUES (5, 'kiwi', NULL)");
    expect_error(db, "ALTER TABLE t ALTER COLUMN note SET NOT NULL", DB_CONSTRAINT);
    /* Savepoints undo a column change made after them. */
    execute(db, "BEGIN");
    execute(db, "SAVEPOINT s1");
    execute(db, "ALTER TABLE t ADD COLUMN later INT DEFAULT 1");
    scalar(db, "SELECT SUM(later) FROM t", DB_BIGINT, 5);
    execute(db, "ROLLBACK TO s1");
    expect_error(db, "SELECT later FROM t", DB_NOT_FOUND);
    execute(db, "COMMIT");
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* WAL replay, checkpoints and snapshots carry the new layout. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE w(k INT PRIMARY KEY, a TEXT, b INT)");
    execute(db, "INSERT INTO w VALUES (1, 'x', 10), (2, 'y', 20)");
    execute(db, "ALTER TABLE w ADD COLUMN c DECIMAL(6,2) DEFAULT 2.50");
    execute(db, "ALTER TABLE w ADD COLUMN stamp DATE DEFAULT CURRENT_DATE");
    execute(db, "ALTER TABLE w DROP COLUMN a");
    execute(db, "ALTER TABLE w ALTER COLUMN b SET DEFAULT 99");
    execute(db, "ALTER TABLE w ALTER COLUMN b SET NOT NULL");
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE w ADD COLUMN d TEXT DEFAULT 'tx'");
    execute(db, "INSERT INTO w(k) VALUES (3)");
    execute(db, "COMMIT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT COUNT(*) FROM w WHERE c = 2.5 AND b IN (10, 20, 99) AND d = 'tx' "
               "AND stamp IS NOT NULL", DB_BIGINT, 3);
    expect_error(db, "INSERT INTO w(k, b) VALUES (9, NULL)", DB_CONSTRAINT);
    expect_error(db, "SELECT a FROM w", DB_NOT_FOUND);
    execute(db, "CHECKPOINT");
    execute(db, "ALTER TABLE w ALTER COLUMN b DROP DEFAULT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    expect_error(db, "INSERT INTO w(k) VALUES (8)", DB_CONSTRAINT);
    sprintf(path, "%s.snap", dir);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    CHECK(db_open_snapshot(&config, path, &copy) == DB_OK);
    diagnostic_db = copy;
    scalar(copy, "SELECT COUNT(*) FROM information_schema.columns WHERE table_name = 'w'", DB_BIGINT, 5);
    CHECK(db_close(copy) == DB_OK);
    CHECK(remove(path) == 0);
    diagnostic_db = db;
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("column change allocation failures checked: %lu\n", (unsigned long)failures);
}

/* UNIQUE constraints are checked at the end of each statement, kept in DSA
 * Swiss maps through undo, TRUNCATE, VACUUM and column changes, and
 * rebuilt from stored rows. */
static void test_unique_constraints(void)
{
    const char *sql[] = {
        "INSERT INTO u VALUES (10, 'k@x', 10, 10, 10), (11, 'l@x', 11, 11, 11)",
        "UPDATE u SET email = CASE id WHEN 1 THEN 'b@x' WHEN 2 THEN 'a@x' END WHERE id < 3",
        "DELETE FROM u WHERE id = 2"
    };
    char dir[] = "dsadb-test-unique-XXXXXX", path[128];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db, *copy;
    db_stmt_t *s;
    db_status_t status;
    size_t i, nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE u(id INT PRIMARY KEY, email TEXT UNIQUE, a INT, b INT, "
                "c INT UNIQUE NULLS NOT DISTINCT, UNIQUE (a, b))");
    execute(db, "INSERT INTO u VALUES (1, 'a@x', 1, 1, NULL), (2, 'b@x', 1, NULL, 2), (3, NULL, 1, NULL, 3)");
    execute(db, "BEGIN");
    execute(db, sql[0]);
    execute(db, sql[1]);
    execute(db, "ROLLBACK");
    failures = 0;
    for (i = 0; i < 3; i++) {
        for (nth = 1; nth < 300; nth++) {
            before = fault.bytes;
            execute(db, "BEGIN");
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            execute(db, "ROLLBACK");
            CHECK(before == fault.bytes);
            if (status == DB_OK) break;
            failures++;
        }
        CHECK(nth < 300);
    }
    /* A swap is fine at statement level; a lasting duplicate is not. */
    CHECK(execute(db, sql[1]) == 2);
    scalar(db, "SELECT id FROM u WHERE email = 'a@x'", DB_INTEGER, 2);
    expect_error(db, "UPDATE u SET email = 'z@x' WHERE id < 3", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO u VALUES (4, 'c@x', 9, 9, NULL)", DB_CONSTRAINT);
    CHECK(strstr(db_last_error(db)->message, "u_c_key") != NULL);
    CHECK(execute(db, "INSERT INTO u VALUES (4, 'c@x', 1, NULL, 4)") == 1);
    expect_error(db, "INSERT INTO u VALUES (5, 'd@x', 1, 1, 5)", DB_CONSTRAINT);
    CHECK(execute(db, "INSERT INTO u VALUES (5, 'd@x', 1, 1, 5), (6, 'e@x', 2, 2, 6) "
                      "ON CONFLICT DO NOTHING") == 1);
    /* TRUNCATE, rollback and VACUUM keep the maps in step. */
    execute(db, "BEGIN");
    execute(db, "TRUNCATE u");
    CHECK(execute(db, "INSERT INTO u VALUES (1, 'a@x', 1, 1, NULL)") == 1);
    execute(db, "ROLLBACK");
    expect_error(db, "INSERT INTO u VALUES (7, 'a@x', 7, 7, 7)", DB_CONSTRAINT);
    CHECK(execute(db, "DELETE FROM u WHERE id IN (1, 3)") == 2);
    execute(db, "VACUUM");
    expect_error(db, "INSERT INTO u VALUES (7, 'e@x', 7, 7, 7)", DB_CONSTRAINT);
    CHECK(execute(db, "UPDATE u SET email = 'f@x' WHERE id = 6") == 1);
    CHECK(execute(db, "INSERT INTO u VALUES (7, 'e@x', 7, 7, 7)") == 1);
    /* Column changes shift the constrained positions. */
    execute(db, "ALTER TABLE u ADD COLUMN extra TEXT DEFAULT 'x'");
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE u DROP COLUMN email");
    execute(db, "ROLLBACK");
    execute(db, "CREATE TABLE v(skip INT, k INT UNIQUE)");
    execute(db, "INSERT INTO v VALUES (1, 1), (2, 2)");
    execute(db, "ALTER TABLE v DROP COLUMN skip");
    expect_error(db, "INSERT INTO v VALUES (2)", DB_CONSTRAINT);
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE v ADD COLUMN skip2 INT");
    execute(db, "ROLLBACK");
    expect_error(db, "UPDATE v SET k = 1 WHERE k = 2", DB_CONSTRAINT);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* Stored rows rebuild the maps after WAL replay and from snapshots. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY, code VARCHAR(4) UNIQUE, x INT, CONSTRAINT xs UNIQUE NULLS NOT DISTINCT (x))");
    execute(db, "INSERT INTO p VALUES (1, 'aa', NULL), (2, 'bb', 2)");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    expect_error(db, "INSERT INTO p VALUES (3, 'aa', 3)", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO p VALUES (3, 'cc', NULL)", DB_CONSTRAINT);
    execute(db, "CHECKPOINT");
    CHECK(execute(db, "INSERT INTO p VALUES (3, 'cc', 3)") == 1);
    sprintf(path, "%s.snap", dir);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    CHECK(db_open_snapshot(&config, path, &copy) == DB_OK);
    diagnostic_db = copy;
    expect_error(copy, "INSERT INTO p VALUES (4, 'cc', 4)", DB_CONSTRAINT);
    CHECK(row_count(copy, "SELECT * FROM information_schema.table_constraints WHERE constraint_type = 'UNIQUE'") == 2);
    CHECK(db_close(copy) == DB_OK);
    CHECK(remove(path) == 0);
    diagnostic_db = db;
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    expect_error(db, "UPDATE p SET x = NULL WHERE id = 3", DB_CONSTRAINT);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("UNIQUE allocation failures checked: %lu\n", (unsigned long)failures);
}

/* Run sql with every allocation failing in turn until one run needs no
 * failed allocation: failures report DB_NOMEM and free what they took.
 * A first run grows the database's own vectors, which keep capacity. The
 * statement must be repeatable. */
static unsigned long allocation_sweep(db_t *db, fault_allocator_t *fault, const char *sql)
{
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t nth, before;
    unsigned long failures;
    s = prepare(db, sql);
    CHECK(db_execute(s) == DB_OK);
    if (db_column_count(s)) {
        while ((status = db_next(s, &b)) == DB_ROW) {}
        CHECK(status == DB_DONE);
    }
    db_finalize(s);
    failures = 0;
    for (nth = 1; nth < 100000; nth++) {
        before = fault->bytes;
        fault->calls = 0; fault->fail_at = nth;
        s = NULL;
        status = db_prepare(db, sql, &s);
        if (status == DB_OK) status = db_execute(s);
        if (status == DB_OK && db_column_count(s)) {
            while ((status = db_next(s, &b)) == DB_ROW) {}
            if (status == DB_DONE) status = DB_OK;
        }
        fault->fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        if (status == DB_NOMEM) {
            if (before != fault->bytes)
                fprintf(stderr, "allocation %lu of %s keeps %ld bytes\n", (unsigned long)nth, sql,
                        (long)fault->bytes - (long)before);
            CHECK(db_last_error(db)->code == DB_NOMEM);
            CHECK(before == fault->bytes);
        }
        if (status == DB_OK && fault->calls < nth) break;
        failures++;
    }
    CHECK(nth < 100000);
    return failures;
}

/* 0.87.0 syntax: nested comments, UNKNOWN, extended CASE, row value
 * predicates, multiple assignment, hypothetical set functions, recursive
 * views, USING aliases, NTH_VALUE FROM LAST, SUBSTRING SIMILAR and length
 * units, with allocation failures throughout. */
static void test_syntax_extras(void)
{
    fault_allocator_t fault;
    db_config_t config;
    const db_batch_t *batch;
    db_t *db;
    char sql[2048], nested[1024], part[64];
    unsigned long failures;
    size_t i, k;
    static const char *const sweeps[] = {
        "SELECT SUBSTRING(REPEAT('ab', 20) || 'c' SIMILAR '%#\"b(ab)*#\"c' ESCAPE '#')",
        "SELECT g, RANK(2, 'b') WITHIN GROUP (ORDER BY x, y DESC), CUME_DIST(3, 'a') WITHIN GROUP (ORDER BY x, y), "
        "DENSE_RANK(1, NULL) WITHIN GROUP (ORDER BY x NULLS LAST, y), PERCENT_RANK(4, 'c') WITHIN GROUP "
        "(ORDER BY x DESC, y) FILTER (WHERE id % 2 = 0) FROM h GROUP BY g",
        "SELECT RANK(5) WITHIN GROUP (ORDER BY x) FROM h WHERE id < 0",
        "SELECT id FROM t WHERE (a, b) < (SELECT x, y FROM u WHERE u.id = t.id) OR (a, b) IS NULL",
        "SELECT id FROM t WHERE (a, b) = ANY (SELECT x, y FROM u) OR (a, b) <> ALL (SELECT y, x FROM u)",
        "UPDATE t SET (a, b) = (SELECT x, y FROM u WHERE u.id = t.id), c = 'set' WHERE id < 5",
        "UPDATE t SET (b, a) = (a, b) WHERE id >= 5",
        "MERGE INTO t USING u ON t.id = u.id WHEN MATCHED THEN UPDATE SET (a, b) = (SELECT u.y, u.x)",
        "CREATE OR REPLACE RECURSIVE VIEW nums (n) AS SELECT 1 UNION ALL SELECT n + 1 FROM nums WHERE n < 20",
        "SELECT SUM(n) FROM nums",
        "SELECT j.id, a, x FROM t FULL JOIN u USING (id) AS j",
        "SELECT NTH_VALUE(a, 2) FROM LAST IGNORE NULLS OVER (ORDER BY id ROWS BETWEEN 3 PRECEDING AND "
        "CURRENT ROW EXCLUDE CURRENT ROW) FROM t",
        "SELECT CASE a WHEN 1, 2 THEN 'x' WHEN IN (SELECT x FROM u) THEN 'y' WHEN IS NULL THEN 'z' END FROM t",
        "SELECT CASE ROW_NUMBER() OVER (ORDER BY id) WHEN <= 2 THEN 1 WHEN BETWEEN 3 AND 4 THEN 2 END FROM t",
        "SELECT a + 1, CASE a + 1 WHEN < 3 THEN a + 1 ELSE 0 END, COUNT(*) FROM t GROUP BY a + 1",
        "SELECT POSITION('\xc3\xa9' IN 'ab\xc3\xa9' USING OCTETS), SUBSTRING('ab\xc3\xa9' FROM 3 USING OCTETS), "
        "OVERLAY('ab\xc3\xa9' PLACING 'x' FROM 1 FOR 1 USING OCTETS), CHAR_LENGTH('ab\xc3\xa9' USING OCTETS)",
        "SELECT t.id, c FROM NEW TABLE (UPDATE t SET c = 'n' WHERE id < 3)",
        "SELECT id FROM OLD TABLE (UPDATE t SET c = 'r' WHERE id < 3)",
        "SELECT SINH(1), COSH(1), TANH(1), CURRENT_TIMESTAMP(3), UNKNOWN /* a /* b */ */",
        /* Hybrid hash grouping: groups that fit, groups that spill, sorted output. */
        "SELECT g, MIN(y), MAX(y), COUNT(*), AVG(x) FROM h GROUP BY g HAVING COUNT(*) > 1",
        "SELECT y || CAST(x AS VARCHAR(3)), MAX(y), SUM(id) FROM h GROUP BY y || CAST(x AS VARCHAR(3)), id % 37",
        "SELECT g, COUNT(*) FROM h GROUP BY g ORDER BY 2 DESC LIMIT 2",
        "SELECT DISTINCT y, id % 50 FROM h ORDER BY 2, 1",
        /* PostgreSQL's contrib modules (contrib.c). */
        "SELECT similarity(y, 'ab'), word_similarity('ab', y || ' x\xc3\xa9y'), strict_word_similarity('b', y), "
        "show_trgm(y || ' \xc3\xa9t\xc3\xa9'), y % 'ab', y <-> 'bc' FROM h WHERE id < 4",
        "SELECT unaccent('cr\xc3\xa8me \xc3\x86sir'), levenshtein(y, 'abc'), levenshtein_less_equal(y, 'b', 1), "
        "soundex(y), difference(y, 'b') FROM h WHERE id < 3",
        "SELECT digest(y, 'sha512'), hmac(y, 'k', 'sha224'), uuid_generate_v5(uuid_ns_url(), y), "
        "length(gen_random_bytes(8)), length(uuid_generate_v1mc()) FROM h WHERE id < 3",
        /* Network addresses (inet.c). */
        "SELECT CAST('10.' || CAST(id AS VARCHAR(3)) || '/16' AS inet), CAST('2001:db8::' || CAST(id AS VARCHAR(3)) "
        "AS inet), network(CAST('10.1.2.3/' || CAST(8 + id AS VARCHAR(3)) AS inet)), "
        "CAST('10.1.2.3/8' AS inet) >> CAST('10.' || CAST(id AS VARCHAR(3)) || '.0.1' AS inet), "
        "CAST('08:00:2b:01:02:0' || CAST(id AS VARCHAR(1)) AS macaddr8) FROM h WHERE id < 4",
        /* JSON_TABLE: each column's reading, nested and sibling paths. */
        "SELECT h.id, j.* FROM h, JSON_TABLE('{\"a\": [{\"k\": ' || CAST(id AS VARCHAR(3)) || ', \"s\": \"' || "
        "COALESCE(y, 'n') || '\", \"p\": [1, 2]}, {\"k\": \"x\"}]}', '$.a[*] ? (@.k != $no)' PASSING 9 AS no "
        "COLUMNS (n FOR ORDINALITY, k INTEGER PATH '$.k' DEFAULT -1 ON ERROR, s TEXT, w JSONB PATH '$.p[*]' WITH "
        "WRAPPER, q TEXT PATH '$.s' OMIT QUOTES, e BOOLEAN EXISTS PATH '$.s', NESTED PATH '$.p[*]' COLUMNS (v INTEGER "
        "PATH '$'), NESTED PATH '$.s' COLUMNS (t TEXT PATH '$' DEFAULT 'none' ON EMPTY))) AS j WHERE h.id < 4",
        /* PostgreSQL's built-in functions (builtins.c). */
        "SELECT to_regclass('h'), to_regclass('none'), to_regtype('integer'), convert_from(convert_to(y || "
        "'\xc3\xa9', 'LATIN1'), 'LATIN1'), get_bit(set_bit(convert_to(y, 'UTF8'), 1, 1), 1), "
        "uuid_extract_version(uuidv7()), CAST(UPPER(gen_random_uuid()) AS uuid) IS NOT NULL, unistr('\\0061' || y), "
        "to_bin(id), to_oct(id), pg_size_bytes(CAST(id AS VARCHAR(3)) || ' kB'), crc32c(y), "
        "int8send(CAST(id AS BIGINT)), length(timeofday()), clock_timestamp() IS NOT NULL FROM h WHERE id < 4",
        /* pgcrypto's crypt and gen_salt (crypt.c). */
        "SELECT crypt(y, '$2a$04$CCCCCCCCCCCCCCCCCCCCC.'), crypt(y, '$1$abc'), crypt(y, '$5$rounds=1000$abc'), "
        "crypt(y, '$6$rounds=1000$abc'), length(gen_salt('bf', 4)), length(gen_salt('sha512crypt')) FROM h "
        "WHERE id < 3",
        /* MERGE ... RETURNING and merge_action(). */
        "MERGE INTO u USING (SELECT id, a FROM t WHERE id < 6) AS s ON u.id = s.id + 1000 WHEN MATCHED THEN "
        "UPDATE SET x = s.a WHEN NOT MATCHED THEN INSERT VALUES (s.id + 1000, s.a, 0) "
        "RETURNING merge_action(), u.id, u.x",
        /* Functions that change data: a query over the table they change. */
        "SELECT sweep_bump(id), a FROM t WHERE id < 4 ORDER BY id",
        "SELECT sweep_note('x'), sweep_two('y')",
        /* Defaults of any expression: an upsert's proposed row, SET DEFAULT, MERGE. */
        "INSERT INTO sweep_def (id) VALUES (1) ON CONFLICT (id) DO UPDATE SET t = DEFAULT, d = DEFAULT",
        "UPDATE sweep_def SET n = DEFAULT, t = DEFAULT WHERE id = 1",
        "MERGE INTO sweep_def USING (VALUES (1)) AS s (k) ON sweep_def.id = s.k WHEN MATCHED THEN "
        "UPDATE SET t = DEFAULT WHEN NOT MATCHED THEN INSERT (id) VALUES (s.k)"
    };
    db_config_init(&config);
    db = open_db(&config);
    /* Comments nest; UNKNOWN is the null BOOLEAN. */
    /* SQLSTATE: from the failure, "00000" after a success. */
    expect_error(db, "SELECT 1 / 0", DB_RANGE);
    CHECK(!strcmp(db_last_error(db)->sqlstate, "22012"));
    expect_error(db, "SELECT * FROM missing_table", DB_NOT_FOUND);
    CHECK(!strcmp(db_last_error(db)->sqlstate, "42P01"));
    scalar(db, "SELECT 1 /* a /* b */ c */ + 1", DB_INTEGER, 2);
    CHECK(!strcmp(db_last_error(db)->sqlstate, "00000"));
    CHECK(!strcmp(db_status_sqlstate(DB_SYNTAX), "42601") && !strcmp(db_status_sqlstate(DB_NOMEM), "53200"));
    expect_error(db, "SELECT 1 /* a /* b */", DB_SYNTAX);
    scalar(db, "SELECT UNKNOWN IS NULL AND (TRUE OR UNKNOWN)", DB_BOOLEAN, 1);
    scalar(db, "SELECT NOT UNKNOWN", DB_NULL, 0);
    /* Extended CASE: predicates on the operand, several per WHEN. */
    scalar(db, "SELECT CASE 5 WHEN < 3 THEN 1 WHEN BETWEEN 4 AND 6 THEN 2 END", DB_INTEGER, 2);
    scalar(db, "SELECT CASE 7 WHEN 1, 7, 9 THEN 1 ELSE 0 END", DB_INTEGER, 1);
    scalar(db, "SELECT CASE NULL WHEN IS NULL THEN 3 END", DB_INTEGER, 3);
    scalar(db, "SELECT CASE 'abc' WHEN NOT LIKE 'a%' THEN 1 WHEN LIKE '_b%' THEN 2 END", DB_INTEGER, 2);
    /* Nested in predicates, deeper than the operand stack starts. */
    nested[0] = '\0';
    for (k = 12; k >= 1; k--) {
        sprintf(part, "CASE %lu WHEN < (", (unsigned long)k);
        strcat(nested, part);
    }
    strcat(nested, "100");
    for (k = 1; k <= 12; k++) {
        sprintf(part, ") THEN %lu ELSE 0 END", (unsigned long)(k + 100));
        strcat(nested, part);
    }
    strcpy(sql, "SELECT ");
    strcat(sql, nested);
    scalar(db, sql, DB_INTEGER, 112);
    expect_error(db, "SELECT CASE 1 WHEN LIKE 'a' THEN 1 END", DB_TYPE);
    /* Row value predicates and the hyperbolic functions. */
    scalar(db, "SELECT (1, 2) = (SELECT 1, 2) AND (NULL, NULL) IS NULL AND (1, NULL) IS NOT NULL IS FALSE",
           DB_BOOLEAN, 1);
    scalar(db, "SELECT (1, 2) < (SELECT 1, 3 WHERE FALSE)", DB_NULL, 0);
    expect_error(db, "SELECT (1, 2) = (SELECT 1)", DB_TYPE);
    double_scalar(db, "SELECT TANH(0) + SINH(0) + COSH(0)", 1.0);
    scalar(db, "SELECT CHAR_LENGTH(SUBSTRING('foobar' SIMILAR '%#\"o_b#\"%' ESCAPE '#'))", DB_INTEGER, 3);
    scalar(db, "SELECT SUBSTRING('foobar' SIMILAR '#\"o_b#\"%' ESCAPE '#') IS NULL", DB_BOOLEAN, 1);
    expect_error(db, "SELECT SUBSTRING('abc' SIMILAR 'a#\"b' ESCAPE '#')", DB_RANGE);
    scalar(db, "SELECT CAST(RANK(3) WITHIN GROUP (ORDER BY v) AS INTEGER) FROM (VALUES (1), (2), (3), (4)) AS t (v)",
           DB_INTEGER, 3);
    scalar(db, "SELECT CAST(DENSE_RANK(3) WITHIN GROUP (ORDER BY v DESC) AS INTEGER) FROM "
               "(VALUES (5), (5), (4), (3)) AS t (v)", DB_INTEGER, 3);
    close_db(db);

    /* Every new path under allocation failure, with spilled sorts. */
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    db_set_sort_memory(db, 4096);
    execute(db, "CREATE TABLE h (id INTEGER PRIMARY KEY, g INTEGER, x INTEGER, y TEXT)");
    for (i = 0; i < 300; i++) {
        sprintf(sql, "INSERT INTO h VALUES (%lu, %lu, %s, %s)", (unsigned long)i, (unsigned long)(i % 4),
                i % 7 == 0 ? "NULL" : i % 5 == 0 ? "3" : i % 3 == 0 ? "1" : "2",
                i % 11 == 0 ? "NULL" : i % 2 ? "'a'" : "'b'");
        execute(db, sql);
    }
    execute(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c TEXT)");
    execute(db, "CREATE TABLE u (id INTEGER PRIMARY KEY, x INTEGER, y INTEGER)");
    for (i = 0; i < 12; i++) {
        sprintf(sql, "INSERT INTO t VALUES (%lu, %s, %lu, 'r')", (unsigned long)i,
                i % 4 == 0 ? "NULL" : i % 2 ? "1" : "2", (unsigned long)(i % 3));
        execute(db, sql);
        sprintf(sql, "INSERT INTO u VALUES (%lu, %lu, %lu)", (unsigned long)(i * 2), (unsigned long)(i % 3),
                (unsigned long)(i % 2));
        execute(db, sql);
    }
    {
        /* Few groups never reach the group sort, and computed keys leave
         * no per-row text behind. */
        db_stmt_t *s;
        db_sort_stats_t stats;
        db_memory_stats_t before, after;
        s = prepare(db, "SELECT g, COUNT(*), MAX(y) FROM h GROUP BY g");
        CHECK(strstr(db_explain(s), "HYBRID HASH GROUP") != NULL);
        CHECK(db_execute(s) == DB_OK);
        while (db_next(s, &batch) == DB_ROW) {}
        db_group_sort_stats(s, &stats);
        CHECK(stats.method == DB_SORT_NONE && stats.input_rows == 0);
        db_finalize(s);
        db_memory_stats(db, &before);
        s = prepare(db, "SELECT REPEAT(COALESCE(y, 'n'), 300) || CAST(g AS VARCHAR(2)), COUNT(*) FROM h "
                        "GROUP BY REPEAT(COALESCE(y, 'n'), 300) || CAST(g AS VARCHAR(2))");
        CHECK(db_execute(s) == DB_OK);
        while (db_next(s, &batch) == DB_ROW) {}
        db_memory_stats(db, &after);
        CHECK(after.peak - before.used < 60000);
        db_finalize(s);
    }
    /* Functions that change data, each statement of the sweep leaving the
     * tables as large as they were. */
    execute(db, "CREATE TABLE sweep_log (id SERIAL PRIMARY KEY, m TEXT)");
    execute(db, "INSERT INTO sweep_log (m) VALUES ('seed')");
    execute(db, "CREATE FUNCTION sweep_bump(k INTEGER) RETURNS INTEGER LANGUAGE plpgsql AS $$ BEGIN "
                "UPDATE t SET b = b + 1 WHERE id = k; RETURN (SELECT b FROM t WHERE id = k); END $$");
    execute(db, "CREATE FUNCTION sweep_note(v TEXT) RETURNS INTEGER LANGUAGE sql AS $$ "
                "UPDATE sweep_log SET m = v WHERE id = 1 RETURNING id $$");
    execute(db, "CREATE FUNCTION sweep_two(v TEXT) RETURNS BIGINT LANGUAGE sql AS $$ UPDATE sweep_log SET m = v "
                "WHERE id = 1; DELETE FROM sweep_log WHERE id = 99; SELECT COUNT(*) FROM sweep_log $$");
    execute(db, "CREATE SEQUENCE sweep_seq");
    execute(db, "CREATE TABLE sweep_def (id INTEGER PRIMARY KEY, n BIGINT DEFAULT nextval('sweep_seq') * 2, "
                "t TEXT DEFAULT 'v' || CAST(nextval('sweep_seq') AS TEXT) || REPEAT('x', 40), d DATE DEFAULT now())");
    execute(db, "INSERT INTO sweep_def (id) VALUES (1)");
    failures = 0;
    for (i = 0; i < sizeof(sweeps) / sizeof(sweeps[0]); i++) failures += allocation_sweep(db, &fault, sweeps[i]);
    strcpy(sql, "SELECT ");
    strcat(sql, nested);
    failures += allocation_sweep(db, &fault, sql);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("syntax extras allocation failures checked: %lu\n", failures);
}

/* The first integer column of every row, joined with spaces. */
static void column_text(db_stmt_t *s, char *out)
{
    const db_batch_t *batch;
    db_status_t status;
    size_t r;
    char part[32];
    out[0] = '\0';
    while ((status = db_next(s, &batch)) == DB_ROW)
        for (r = 0; r < batch->row_count; r++) {
            sprintf(part, "%s%ld", out[0] ? " " : "", ((const long *)batch->columns[0].integers)[r]);
            strcat(out, part);
        }
    CHECK(status == DB_DONE);
}

/* 0.89.0 ordered key view: a limited ORDER BY the primary key reads only
 * the rows it returns; ranges and DML find their rows through it; under
 * allocation failures the view is dropped and the statement falls back
 * to a scan with the same result. */
static void test_key_order(void)
{
    static const char *const queries[] = {
        "SELECT id FROM o WHERE id > 150 ORDER BY id LIMIT 6",
        "SELECT id FROM o WHERE id <= 900 ORDER BY id DESC LIMIT 4 OFFSET 2",
        "SELECT id FROM o ORDER BY id DESC LIMIT 3",
        "SELECT COUNT(*) FROM o WHERE id >= 980",
        "SELECT id FROM o WHERE id BETWEEN 400 AND 700 AND v % 50 = 0"
    };
    fault_allocator_t fault;
    db_config_t config;
    db_sort_stats_t stats;
    db_stmt_t *s;
    db_status_t status;
    db_t *db;
    char sql[256], expected[5][512], got[512];
    unsigned long failures;
    size_t i, q, nth, before;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE o (id INTEGER PRIMARY KEY, v INTEGER)");
    /* Keys out of order: the view sorts them when it is built. */
    for (i = 0; i < 400; i++) {
        sprintf(sql, "INSERT INTO o VALUES (%lu, %lu)", (unsigned long)((i * 7919) % 1000), (unsigned long)i);
        execute(db, sql);
    }
    s = prepare(db, queries[0]);
    CHECK(!strcmp(db_explain(s), "ADAPTIVE PRIMARY KEY RANGE | TOP-N IN PRIMARY KEY ORDER"));
    CHECK(db_execute(s) == DB_OK);
    column_text(s, got);
    CHECK(!strcmp(got, "152 155 158 161 164 165"));
    db_sort_stats(s, &stats);
    CHECK(stats.method == DB_SORT_TOP_N && stats.input_rows == 6);
    db_finalize(s);
    /* Without a WHERE clause too, and only the rows the limit returns. */
    s = prepare(db, queries[2]);
    CHECK(db_execute(s) == DB_OK);
    column_text(s, got);
    CHECK(!strcmp(got, "999 996 993"));
    db_sort_stats(s, &stats);
    CHECK(stats.input_rows == 3);
    db_finalize(s);
    /* Inserted out of order: pending until the next reader merges them. */
    execute(db, "INSERT INTO o VALUES (153, 0), (1500, 0), (151, 0)");
    execute(db, "DELETE FROM o WHERE id = 152");
    s = prepare(db, queries[0]);
    CHECK(db_execute(s) == DB_OK);
    column_text(s, got);
    CHECK(!strcmp(got, "151 153 155 158 161 164"));
    db_finalize(s);
    CHECK(execute(db, "UPDATE o SET v = -v WHERE id > 990") == 4);
    CHECK(row_count(db, "SELECT id FROM o WHERE id < 160 AND v > 0 ORDER BY id") == 62);
    CHECK(db_integrity_check(db) == DB_OK);
    for (q = 0; q < sizeof(queries) / sizeof(queries[0]); q++) {
        s = prepare(db, queries[q]);
        CHECK(db_execute(s) == DB_OK);
        column_text(s, expected[q]);
        db_finalize(s);
    }
    /* Each run first discards the view (TRUNCATE rolled back), so the
     * view is built under every failing allocation in turn. */
    failures = 0;
    for (q = 0; q < sizeof(queries) / sizeof(queries[0]); q++) {
        for (nth = 1; nth < 100000; nth++) {
            execute(db, "BEGIN");
            execute(db, "TRUNCATE TABLE o");
            execute(db, "ROLLBACK");
            before = fault.calls = 0;
            (void)before;
            fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, queries[q], &s);
            if (status == DB_OK) status = db_execute(s);
            if (status == DB_OK) {
                fault.fail_at = 0;
                column_text(s, got);
                CHECK(!strcmp(got, expected[q]));
            }
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_OK || status == DB_NOMEM);
            if (status == DB_OK && fault.calls < nth) break;
            failures++;
        }
        CHECK(nth < 100000);
    }
    failures += allocation_sweep(db, &fault, "UPDATE o SET v = v + 1 WHERE id BETWEEN 100 AND 800");
    failures += allocation_sweep(db, &fault, "DELETE FROM o WHERE id > 5000");
    CHECK(db_integrity_check(db) == DB_OK);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("primary key order allocation failures checked: %lu\n", failures);
}

static void test_sql2023_literals(void)
{
    db_config_t config;
    db_t *db;
    db_config_init(&config);
    db = open_db(&config);
    /* T661 radix prefixes and T662 digit separators. */
    scalar(db, "SELECT 0xFF + 0o17 + 0b101 + 0XA + 0B1", DB_INTEGER, 286);
    scalar(db, "SELECT 1_000_000", DB_INTEGER, 1000000);
    scalar(db, "SELECT 0x7FFF_FFFF", DB_INTEGER, 2147483647L);
    scalar(db, "SELECT -0x8000_0000", DB_INTEGER, -2147483647L - 1);
    scalar(db, "SELECT 0x8000_0000 = 2147483648", DB_BOOLEAN, 1);
    scalar(db, "SELECT 0x7FFF_FFFF_FFFF_FFFF = 9223372036854775807", DB_BOOLEAN, 1);
    scalar(db, "SELECT 1_000.000_5 = 1000.0005", DB_BOOLEAN, 1);
    scalar(db, "SELECT 1_0e1_0 = 1e11", DB_BOOLEAN, 1);
    scalar(db, "SELECT 00012", DB_INTEGER, 12);
    expect_error(db, "SELECT 0x8000000000000000", DB_RANGE);
    expect_error(db, "SELECT 1__0", DB_SYNTAX);
    expect_error(db, "SELECT 1_", DB_SYNTAX);
    expect_error(db, "SELECT 1._5", DB_SYNTAX);
    expect_error(db, "SELECT 123abc", DB_SYNTAX);
    expect_error(db, "SELECT 0x", DB_SYNTAX);
    expect_error(db, "SELECT 0b102", DB_SYNTAX);
    expect_error(db, "SELECT 1e", DB_SYNTAX);
    /* Continued literals, Unicode escapes and national literals. */
    scalar(db, "SELECT 'a'\n  -- it's\n'b''c' = 'ab''c'", DB_BOOLEAN, 1);
    scalar(db, "SELECT 'a' /* x */\n/* ' */ 'b' = 'ab'", DB_BOOLEAN, 1);
    expect_error(db, "SELECT 'a' 'b'", DB_SYNTAX);
    scalar(db, "SELECT U&'d\\0061t\\+000061' = 'data'", DB_BOOLEAN, 1);
    scalar(db, "SELECT OCTET_LENGTH(U&'!+01F600!!' UESCAPE '!')", DB_INTEGER, 5);
    scalar(db, "SELECT CHAR_LENGTH(u&'\\00e9\\\\')", DB_INTEGER, 2);
    scalar(db, "SELECT N'x' = 'x'", DB_BOOLEAN, 1);
    expect_error(db, "SELECT U&'\\D800'", DB_SYNTAX);
    expect_error(db, "SELECT U&'\\0000'", DB_SYNTAX);
    expect_error(db, "SELECT U&'\\12'", DB_SYNTAX);
    expect_error(db, "SELECT U&'x' UESCAPE '+'", DB_SYNTAX);
    expect_error(db, "SELECT U&'x' UESCAPE 'ab'", DB_SYNTAX);
    scalar(db, "SELECT DATE '2024-01-'\n'15' = DATE '2024-01-15'", DB_BOOLEAN, 1);
    /* Exact values round half away from zero when assigned to integers. */
    scalar(db, "SELECT CAST(2.5 AS INT)", DB_INTEGER, 3);
    scalar(db, "SELECT CAST(-2.5 AS SMALLINT)", DB_INTEGER, -3);
    scalar(db, "SELECT CAST(2.49 AS INT)", DB_INTEGER, 2);
    scalar(db, "SELECT CAST(-0.4 AS INT)", DB_INTEGER, 0);
    scalar(db, "SELECT CAST(1.5 AS BIGINT) = 2", DB_BOOLEAN, 1);
    expect_error(db, "SELECT CAST(2147483647.5 AS INT)", DB_RANGE);
    expect_error(db, "SELECT CAST(32767.5 AS SMALLINT)", DB_RANGE);
    execute(db, "CREATE TABLE r(a INT)");
    execute(db, "INSERT INTO r VALUES (1.5)");
    scalar(db, "SELECT a FROM r", DB_INTEGER, 2);
    close_db(db);
}

static void test_text_functions(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    scalar(db, "SELECT INITCAP('hello wORLD-foo bar1baz') = 'Hello World-Foo Bar1baz'", DB_BOOLEAN, 1);
    scalar(db, "SELECT TRANSLATE('hello', 'el', 'ip') = 'hippo' AND TRANSLATE('h\xc3\xa9llo', '\xc3\xa9l', 'E') = 'hEo'",
           DB_BOOLEAN, 1);
    scalar(db, "SELECT ASCII('A') + ASCII('\xc3\xa9') + ASCII('')", DB_INTEGER, 65 + 233);
    scalar(db, "SELECT CHR(233) = '\xc3\xa9' AND CHR(66) = 'B'", DB_BOOLEAN, 1);
    expect_error(db, "SELECT CHR(55296)", DB_RANGE);
    scalar(db, "SELECT WIDTH_BUCKET(5, 0, 10, 5) * 100 + WIDTH_BUCKET(10, 0, 10, 5) * 10 + WIDTH_BUCKET(-1, 0, 10, 5)",
           DB_INTEGER, 360);
    scalar(db, "SELECT WIDTH_BUCKET(7.5, 10, 0, 4)", DB_INTEGER, 2);
    expect_error(db, "SELECT WIDTH_BUCKET(1, 0, 10, 0)", DB_RANGE);
    expect_error(db, "SELECT WIDTH_BUCKET(1, 5, 5, 2)", DB_RANGE);
    scalar(db, "SELECT LOCALTIMESTAMP = CURRENT_TIMESTAMP AND LOCALTIME = CURRENT_TIME", DB_BOOLEAN, 1);
    /* SIMILAR TO: anchored SQL regular expressions over bytes. */
    scalar(db, "SELECT 'abc' SIMILAR TO '(a|b)+c' AND 'aab' SIMILAR TO 'a{2}b' AND NOT 'aaab' SIMILAR TO 'a{1,2}b'",
           DB_BOOLEAN, 1);
    scalar(db, "SELECT 'A1' SIMILAR TO '[[:UPPER:]][0-9]' AND '%' SIMILAR TO '!%' ESCAPE '!' AND "
               "'abc' NOT SIMILAR TO 'b%'", DB_BOOLEAN, 1);
    scalar(db, "SELECT NULL SIMILAR TO 'a'", DB_NULL, 0);
    scalar(db, "SELECT REPEAT('a', 5000) || 'c' SIMILAR TO '(a|aa)*b'", DB_BOOLEAN, 0);
    expect_error(db, "SELECT 'a' SIMILAR TO '(a'", DB_SYNTAX);
    expect_error(db, "SELECT 'a' SIMILAR TO '[[:NOPE:]]'", DB_SYNTAX);
    expect_error(db, "SELECT 'a' SIMILAR TO 'a{1001}'", DB_SYNTAX);
    expect_error(db, "SELECT 'a' SIMILAR TO 'a' ESCAPE 'xy'", DB_RANGE);
    failures = 0;
    for (nth = 1; nth < 100; nth++) {
        before = fault.bytes;
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, "SELECT 'abcabc' SIMILAR TO '(abc){2}|[x-z]%'", &s);
        if (status == DB_OK) status = db_execute(s);
        if (status == DB_OK) {
            const db_batch_t *b;
            while ((status = db_next(s, &b)) == DB_ROW) {}
            if (status == DB_DONE) status = DB_OK;
        }
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        CHECK(before == fault.bytes);
        if (status == DB_OK && fault.calls < nth) break;
        failures++;
    }
    CHECK(nth < 100);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("SIMILAR TO allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_generated_columns(void)
{
    const char *sql[] = {
        "CREATE TABLE g2(a INT, b TEXT GENERATED ALWAYS AS (CAST(a AS TEXT) || 'x') STORED)",
        "INSERT INTO p (id, price, qty) VALUES (10, 1.5, 2), (11, 2, NULL)",
        "UPDATE p SET qty = qty + 1 WHERE id = 1",
        "INSERT INTO p (id, price, qty) VALUES (1, 1, 1) ON CONFLICT (id) DO UPDATE SET qty = 50",
        "MERGE INTO p USING (SELECT 20 AS id) AS s ON p.id = s.id WHEN NOT MATCHED THEN INSERT (id, price, qty) "
        "VALUES (s.id, 1, 3)"
    };
    char dir[] = "dsadb-test-generated-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t i, nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY, price DECIMAL(8,2), qty INT, "
                "total DECIMAL(12,2) GENERATED ALWAYS AS (price * qty) STORED, "
                "tag TEXT GENERATED ALWAYS AS ('#' || CAST(id AS TEXT)) CHECK (tag <> '#99'))");
    execute(db, "INSERT INTO p (id, price, qty) VALUES (1, 2.50, 4)");
    failures = 0;
    for (i = 0; i < 5; i++) {
        execute(db, "BEGIN");
        execute(db, sql[i]);
        execute(db, "ROLLBACK");
        for (nth = 1; nth < 400; nth++) {
            before = fault.bytes;
            execute(db, "BEGIN");
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            execute(db, "ROLLBACK");
            CHECK(before == fault.bytes);
            if (status == DB_OK) break;
            failures++;
        }
        CHECK(nth < 400);
    }
    scalar(db, "SELECT total = 10 FROM p WHERE id = 1", DB_BOOLEAN, 1);
    CHECK(execute(db, "UPDATE p SET qty = 6 WHERE id = 1") == 1);
    scalar(db, "SELECT total = 15 AND tag = '#1' FROM p", DB_BOOLEAN, 1);
    CHECK(execute(db, "INSERT INTO p VALUES (2, 1, 1, DEFAULT, DEFAULT)") == 1);
    CHECK(execute(db, "INSERT INTO p (id, price) VALUES (3, 1)") == 1);
    scalar(db, "SELECT total FROM p WHERE id = 3", DB_NULL, 0);
    CHECK(execute(db, "UPDATE p SET total = DEFAULT, qty = 2 WHERE id = 3") == 1);
    scalar(db, "SELECT total = 2 FROM p WHERE id = 3", DB_BOOLEAN, 1);
    expect_error(db, "INSERT INTO p VALUES (4, 1, 1, 9, DEFAULT)", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO p (id, total) VALUES (4, 9)", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO p SELECT 4, 1, 1, 1, 'x'", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO p OVERRIDING SYSTEM VALUE VALUES (4, 1, 1, 9, DEFAULT)", DB_CONSTRAINT);
    expect_error(db, "UPDATE p SET total = 1", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO p (id, price, qty) VALUES (99, 1, 1)", DB_CONSTRAINT);
    expect_error(db, "MERGE INTO p USING (SELECT 1 AS id) AS s ON p.id = s.id WHEN MATCHED THEN "
                     "UPDATE SET tag = 'x'", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE p DROP COLUMN qty", DB_CONSTRAINT);
    /* A generated column can be dropped, and the drop undone. */
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE p DROP COLUMN total");
    execute(db, "ROLLBACK");
    scalar(db, "SELECT total = 2 FROM p WHERE id = 3", DB_BOOLEAN, 1);
    expect_error(db, "ALTER TABLE p RENAME COLUMN price TO cost", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE p ALTER COLUMN total SET DEFAULT 1", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE bad(a INT, b INT GENERATED ALWAYS AS (b + 1))", DB_TYPE);
    expect_error(db, "CREATE TABLE bad(a INT, b INT GENERATED ALWAYS AS (a), c INT GENERATED ALWAYS AS (b))",
                 DB_TYPE);
    expect_error(db, "CREATE TABLE bad(a INT, b INT GENERATED ALWAYS AS (a || 'x'))", DB_TYPE);
    expect_error(db, "CREATE TABLE bad(a INT, b INT GENERATED ALWAYS AS (a + ?))", DB_TYPE);
    expect_error(db, "CREATE TABLE bad(a INT, b INT PRIMARY KEY GENERATED ALWAYS AS (a))", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE bad(a INT, b INT GENERATED BY DEFAULT AS (a))", DB_SYNTAX);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* Expressions are stored, replayed and reloaded; DROP COLUMN shifts them. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE g(id INT PRIMARY KEY, a INT, b INT GENERATED ALWAYS AS (a * 2), c TEXT, "
                "d INT GENERATED ALWAYS AS (a + 100))");
    execute(db, "INSERT INTO g (id, a) VALUES (1, 5)");
    execute(db, "ALTER TABLE g DROP COLUMN c");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(execute(db, "INSERT INTO g (id, a) VALUES (2, 7)") == 1);
    scalar(db, "SELECT SUM(b) + SUM(d) FROM g", DB_BIGINT, 236);
    execute(db, "CHECKPOINT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(execute(db, "UPDATE g SET a = 1") == 2);
    scalar(db, "SELECT SUM(b) + SUM(d) FROM g", DB_BIGINT, 206);
    expect_error(db, "UPDATE g SET d = 1", DB_CONSTRAINT);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("generated column allocation failures checked: %lu\n", (unsigned long)failures);
}

/* A stable digest of every row of the test schema, to compare states. */
static long fk_digest(db_t *db)
{
    db_stmt_t *s;
    const db_batch_t *b;
    long total;
    s = prepare(db, "SELECT CAST(COALESCE(SUM(id * 7 + COALESCE(u, 3)), 0) + "
                    "(SELECT COALESCE(SUM(id * 11 + COALESCE(pid, 5) * 13 + COALESCE(pu, 2)), 0) FROM c) + "
                    "(SELECT COALESCE(SUM(id * 17 + COALESCE(cid, 1)), 0) FROM g) + "
                    "(SELECT COUNT(*) * 1000 FROM c) AS INT) FROM p");
    CHECK(db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW);
    total = b->columns[0].integers[0];
    db_finalize(s);
    return total;
}

static void test_foreign_keys(void)
{
    const char *sql[] = {
        "CREATE TABLE c3(id INT PRIMARY KEY, pid INT REFERENCES p ON DELETE CASCADE, "
        "FOREIGN KEY (id) REFERENCES c(id))",
        "INSERT INTO c (id, pid, pu, w) VALUES (10, 1, 10, 0), (11, 2, NULL, 0)",
        "DELETE FROM p WHERE id = 1",
        "UPDATE p SET id = 50, u = 60 WHERE id = 2",
        "UPDATE c SET pu = 30 WHERE id = 1",
        "MERGE INTO c USING (SELECT 12 AS id) AS s ON c.id = s.id WHEN NOT MATCHED THEN "
        "INSERT (id, pid, pu, w) VALUES (s.id, 3, 30, 1)",
        "INSERT INTO p VALUES (3, 31, 0) ON CONFLICT (id) DO UPDATE SET u = excluded.u"
    };
    char dir[] = "dsadb-test-references-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t i, nth, before, failures;
    long digest;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY, u INT UNIQUE, v INT)");
    execute(db, "CREATE TABLE c(id INT PRIMARY KEY, pid INT REFERENCES p ON DELETE CASCADE ON UPDATE CASCADE, "
                "pu INT DEFAULT 30 REFERENCES p(u) ON DELETE SET DEFAULT ON UPDATE SET NULL, "
                "w INT CHECK (w < 100), tag TEXT GENERATED ALWAYS AS ('c' || CAST(pid AS TEXT)) STORED)");
    execute(db, "CREATE TABLE g(id INT PRIMARY KEY, cid INT REFERENCES c ON DELETE SET NULL)");
    execute(db, "INSERT INTO p VALUES (1, 10, 0), (2, 20, 0), (3, 30, 0)");
    execute(db, "INSERT INTO c (id, pid, pu, w) VALUES (1, 1, 20, 0), (2, 2, 10, 0), (3, 1, NULL, 0)");
    execute(db, "INSERT INTO g VALUES (1, 1), (2, 3), (3, NULL)");
    failures = 0;
    for (i = 0; i < sizeof(sql) / sizeof(*sql); i++) {
        execute(db, "BEGIN");
        s = prepare(db, sql[i]);
        CHECK(db_execute(s) == DB_OK);
        db_finalize(s);
        execute(db, "ROLLBACK");
        for (nth = 1; nth < 500; nth++) {
            before = fault.bytes;
            execute(db, "BEGIN");
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            execute(db, "ROLLBACK");
            CHECK(before == fault.bytes);
            if (status == DB_OK) break;
            failures++;
        }
        CHECK(nth < 500);
    }
    /* Autocommit: a statement that fails part way leaves no trace. */
    for (i = 2; i < 4; i++) {
        digest = fk_digest(db);
        for (nth = 1; nth < 500; nth++) {
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            if (status == DB_OK) break;
            CHECK(fk_digest(db) == digest);
            failures++;
        }
        CHECK(nth < 500);
    }
    /* DELETE p.1 cascaded to c rows 1 and 3, and g's references to them became NULL;
     * UPDATE p 2 -> 50 cascaded c.pid and set c.pu = NULL where it referenced u = 20. */
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM c", DB_INTEGER, 1);
    scalar(db, "SELECT pid * 100 + COALESCE(pu, 7) FROM c WHERE id = 2", DB_INTEGER, 5000 + 30);
    scalar(db, "SELECT tag = 'c50' FROM c", DB_BOOLEAN, 1);
    scalar(db, "SELECT CAST(COUNT(cid) AS INT) FROM g", DB_INTEGER, 0);
    expect_error(db, "INSERT INTO c (id, pid) VALUES (5, 99)", DB_CONSTRAINT);
    expect_error(db, "UPDATE c SET pid = 99", DB_CONSTRAINT);
    expect_error(db, "DELETE FROM p WHERE id = 3", DB_CONSTRAINT); /* SET DEFAULT 30 would dangle */
    expect_error(db, "DROP TABLE p", DB_CONSTRAINT);
    expect_error(db, "TRUNCATE p", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE c DROP COLUMN pid", DB_CONSTRAINT); /* tag reads it: CASCADE drops both */
    expect_error(db, "ALTER TABLE p DROP COLUMN u", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE bad(a INT REFERENCES missing)", DB_NOT_FOUND);
    expect_error(db, "CREATE TABLE bad(a INT REFERENCES p(v))", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE bad(a TEXT REFERENCES p)", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE bad(a INT, b INT, FOREIGN KEY (a, b) REFERENCES p)", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE bad(a INT, g INT GENERATED ALWAYS AS (a) STORED REFERENCES p ON DELETE SET NULL)",
                 DB_CONSTRAINT);
    /* Deleting the last reference makes the parent removable; children drop first. */
    execute(db, "BEGIN");
    execute(db, "DROP TABLE g");
    execute(db, "DROP TABLE c");
    CHECK(execute(db, "DELETE FROM p") == 2);
    execute(db, "DROP TABLE p");
    execute(db, "ROLLBACK");
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.referential_constraints", DB_INTEGER, 3);
    /* The cascade on pid removes c.2 before SET DEFAULT on pu would matter. */
    execute(db, "BEGIN");
    CHECK(execute(db, "DELETE FROM p") == 2);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM c", DB_INTEGER, 0);
    execute(db, "ROLLBACK");
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM c", DB_INTEGER, 1);
    /* A self-referencing chain cascades level by level. */
    execute(db, "CREATE TABLE tree(id INT PRIMARY KEY, up INT REFERENCES tree ON DELETE CASCADE)");
    execute(db, "INSERT INTO tree VALUES (1, NULL)");
    execute(db, "INSERT INTO tree SELECT x, x - 1 FROM generate_series(2, 300) AS s(x)");
    CHECK(execute(db, "DELETE FROM tree WHERE id = 150") == 1);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM tree", DB_INTEGER, 149);
    /* The integrity check knows DOUBLE columns, sequences and identities. */
    execute(db, "CREATE TABLE dbl(x DOUBLE PRECISION, id INT GENERATED ALWAYS AS IDENTITY)");
    execute(db, "INSERT INTO dbl (x) VALUES (1.5)");
    execute(db, "CREATE SEQUENCE seq_check");
    CHECK(db_integrity_check(db) == DB_OK);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* Constraints are logged, replayed and checkpointed; a log record names
     * the parent as it was, and DROP COLUMN renumbers referenced columns. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE p(x INT, id INT PRIMARY KEY, u INT, k INT UNIQUE)");
    execute(db, "BEGIN");
    execute(db, "CREATE TABLE c(id INT PRIMARY KEY, pid INT REFERENCES p ON DELETE CASCADE, "
                "pk INT REFERENCES p(k) ON UPDATE CASCADE)");
    execute(db, "ALTER TABLE p RENAME TO parent");
    execute(db, "INSERT INTO parent VALUES (0, 1, 0, 10), (0, 2, 0, 20)");
    execute(db, "INSERT INTO c VALUES (1, 1, 10), (2, 2, 20)");
    execute(db, "COMMIT");
    execute(db, "ALTER TABLE parent DROP COLUMN x");
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE parent DROP COLUMN u");
    execute(db, "ROLLBACK");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(execute(db, "UPDATE parent SET k = 21 WHERE id = 2") == 1);
    scalar(db, "SELECT pk FROM c WHERE id = 2", DB_INTEGER, 21);
    expect_error(db, "INSERT INTO c VALUES (3, 3, NULL)", DB_CONSTRAINT);
    execute(db, "CHECKPOINT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    CHECK(execute(db, "DELETE FROM parent WHERE id = 1") == 1);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM c", DB_INTEGER, 1);
    expect_error(db, "UPDATE c SET pk = 99", DB_CONSTRAINT);
    expect_error(db, "DROP TABLE parent", DB_CONSTRAINT);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("foreign key allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_constraint_changes(void)
{
    const char *sql[] = {
        "ALTER TABLE p ADD CONSTRAINT small CHECK (v < 1000)",
        "ALTER TABLE p ADD CONSTRAINT pv UNIQUE (v)",
        "ALTER TABLE c ADD CONSTRAINT c_p FOREIGN KEY (pid) REFERENCES p ON DELETE CASCADE",
        "ALTER TABLE p DROP CONSTRAINT positive",
        "ALTER TABLE p DROP CONSTRAINT pu",
        "ALTER TABLE c DROP CONSTRAINT c_pu_fkey"
    };
    char dir[] = "dsadb-test-constraints-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t i, nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY, u INT, v INT, CONSTRAINT positive CHECK (v > 0), "
                "CONSTRAINT pu UNIQUE (u))");
    execute(db, "CREATE TABLE c(id INT PRIMARY KEY, pid INT, pu INT REFERENCES p(id))");
    execute(db, "INSERT INTO p VALUES (1, 10, 5), (2, 20, 6)");
    execute(db, "INSERT INTO c VALUES (1, 1, 1), (2, 2, NULL)");
    failures = 0;
    for (i = 0; i < sizeof(sql) / sizeof(*sql); i++) {
        execute(db, "BEGIN");
        execute(db, sql[i]);
        execute(db, "ROLLBACK");
        for (nth = 1; nth < 300; nth++) {
            before = fault.bytes;
            execute(db, "BEGIN");
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            execute(db, "ROLLBACK");
            CHECK(before == fault.bytes);
            if (status == DB_OK) break;
            failures++;
        }
        CHECK(nth < 300);
    }
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.table_constraints", DB_INTEGER, 5);
    /* Autocommit: a failure part way keeps the constraint list as it was. */
    for (nth = 1; nth < 300; nth++) {
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, "ALTER TABLE p ADD CONSTRAINT pv UNIQUE (v)", &s);
        if (status == DB_OK) status = db_execute(s);
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        if (status == DB_OK) break;
        scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.table_constraints", DB_INTEGER, 5);
        failures++;
    }
    CHECK(nth < 300);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.table_constraints", DB_INTEGER, 6);
    expect_error(db, "INSERT INTO p VALUES (3, 30, 5)", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE p ADD CONSTRAINT big CHECK (v > 5)", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE p ADD CONSTRAINT pv CHECK (v > 0)", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE p ADD CONSTRAINT p_pkey CHECK (v > 0)", DB_CONSTRAINT);
    /* A CHECK's subquery (F671) is checked over the rows there are. */
    expect_error(db, "ALTER TABLE p ADD CHECK (v > (SELECT 1000))", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE p ADD CHECK (v)", DB_TYPE);
    expect_error(db, "ALTER TABLE p ADD UNIQUE (missing)", DB_NOT_FOUND);
    expect_error(db, "ALTER TABLE c ADD FOREIGN KEY (pid) REFERENCES p(u, v)", DB_CONSTRAINT);
    execute(db, "INSERT INTO c VALUES (3, 9, NULL)");
    expect_error(db, "ALTER TABLE c ADD FOREIGN KEY (pid) REFERENCES p", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE p DROP CONSTRAINT p_pkey", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE p DROP CONSTRAINT missing", DB_NOT_FOUND);
    expect_error(db, "ALTER TABLE p DROP CONSTRAINT missing CASCADE", DB_NOT_FOUND);
    execute(db, "ALTER TABLE p DROP CONSTRAINT IF EXISTS missing");
    expect_error(db, "ALTER TABLE p ADD PRIMARY KEY (u)", DB_CONSTRAINT);
    execute(db, "BEGIN");
    execute(db, "CREATE TABLE fresh(a INT)");
    execute(db, "ALTER TABLE fresh ADD CHECK (a > 0)");
    expect_error(db, "INSERT INTO fresh VALUES (0)", DB_CONSTRAINT);
    execute(db, "ALTER TABLE fresh ADD COLUMN b INT, ADD CONSTRAINT fresh_b UNIQUE (b)");
    execute(db, "INSERT INTO fresh VALUES (1, 1)");
    expect_error(db, "INSERT INTO fresh VALUES (2, 1)", DB_CONSTRAINT);
    execute(db, "ROLLBACK");
    /* A prepared write sees a new CHECK only after it is prepared again. */
    s = prepare(db, "INSERT INTO p VALUES (?, ?, ?)");
    execute(db, "ALTER TABLE p ADD CONSTRAINT under CHECK (v < 50)");
    CHECK(db_bind_integer(s, 1, 7) == DB_OK && db_bind_integer(s, 2, 70) == DB_OK && db_bind_integer(s, 3, 60) == DB_OK);
    CHECK(db_execute(s) == DB_STATE);
    db_finalize(s);
    expect_error(db, "INSERT INTO p VALUES (7, 70, 60)", DB_CONSTRAINT);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* Logged changes replay with names and column places as they were. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE p(a INT, id INT PRIMARY KEY, b INT, k INT UNIQUE, v INT)");
    execute(db, "INSERT INTO p VALUES (0, 1, 0, 10, 5), (0, 2, 0, 20, 6)");
    execute(db, "BEGIN");
    execute(db, "CREATE TABLE c(id INT PRIMARY KEY, pk INT REFERENCES p(k) ON UPDATE CASCADE)");
    execute(db, "ALTER TABLE p DROP COLUMN a");
    execute(db, "INSERT INTO c VALUES (1, 10)");
    execute(db, "COMMIT");
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE p ADD CONSTRAINT vcheck CHECK (v < 100)");
    execute(db, "ALTER TABLE p ADD CONSTRAINT pv UNIQUE (v)");
    execute(db, "CREATE TABLE d(id INT PRIMARY KEY, pv INT)");
    execute(db, "COMMIT");
    execute(db, "INSERT INTO d VALUES (1, 6)");
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE d ADD CONSTRAINT d_pv FOREIGN KEY (pv) REFERENCES p(v) ON DELETE SET NULL");
    execute(db, "ALTER TABLE p DROP COLUMN b");
    execute(db, "ALTER TABLE p RENAME TO parent");
    execute(db, "COMMIT");
    execute(db, "ALTER TABLE parent DROP CONSTRAINT vcheck");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    CHECK(execute(db, "UPDATE parent SET k = 11 WHERE id = 1") == 1);
    scalar(db, "SELECT pk FROM c", DB_INTEGER, 11);
    CHECK(execute(db, "DELETE FROM parent WHERE id = 2") == 1);
    scalar(db, "SELECT pv FROM d", DB_NULL, 0);
    CHECK(execute(db, "INSERT INTO parent VALUES (3, 30, 500)") == 1);
    expect_error(db, "INSERT INTO parent VALUES (4, 40, 500)", DB_CONSTRAINT);
    execute(db, "CHECKPOINT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.referential_constraints", DB_INTEGER, 2);
    expect_error(db, "INSERT INTO d VALUES (2, 77)", DB_CONSTRAINT);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("constraint change allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_indexes(void)
{
    const char *sql[] = {
        "CREATE INDEX t_ab ON t (a, b)",
        "CREATE UNIQUE INDEX t_u ON t (u)",
        "INSERT INTO t VALUES (100, 1, 'x', 100), (101, 2, 'y', NULL)",
        "UPDATE t SET a = a + 1 WHERE a = 3",
        "DELETE FROM t WHERE a = 4",
        "INSERT INTO t VALUES (5, 9, 'z', 5) ON CONFLICT (id) DO UPDATE SET a = 9",
        "TRUNCATE t",
        "DROP INDEX t_a",
        "SELECT COUNT(*) FROM t WHERE a = 3",
        "DELETE FROM p WHERE id = 2"
    };
    char dir[] = "dsadb-test-indexes-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t i, nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, a INT, b TEXT, u INT)");
    execute(db, "INSERT INTO t SELECT x, x % 5, CAST(x % 3 AS TEXT), x FROM generate_series(1, 60) AS s(x)");
    execute(db, "CREATE INDEX t_a ON t (a)");
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY)");
    execute(db, "INSERT INTO p VALUES (1), (2), (3)");
    execute(db, "CREATE TABLE c(id INT PRIMARY KEY, pid INT REFERENCES p ON DELETE CASCADE)");
    execute(db, "CREATE INDEX c_pid ON c (pid)");
    execute(db, "INSERT INTO c SELECT x, x % 3 + 1 FROM generate_series(1, 30) AS s(x)");
    failures = 0;
    for (i = 0; i < sizeof(sql) / sizeof(*sql); i++) {
        execute(db, "BEGIN");
        s = prepare(db, sql[i]);
        CHECK(db_execute(s) == DB_OK);
        while (db_column_count(s) && db_next(s, &b) == DB_ROW) {}
        db_finalize(s);
        execute(db, "ROLLBACK");
        for (nth = 1; nth < 300; nth++) {
            before = fault.bytes;
            execute(db, "BEGIN");
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            if (status == DB_OK && db_column_count(s)) {
                while ((status = db_next(s, &b)) == DB_ROW) {}
                if (status == DB_DONE) status = DB_OK;
            }
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            execute(db, "ROLLBACK");
            CHECK(before == fault.bytes);
            CHECK(db_integrity_check(db) == DB_OK);
            if (status == DB_OK) break;
            failures++;
        }
        CHECK(nth < 300);
    }
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE a = 3", DB_INTEGER, 12);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.indexes", DB_INTEGER, 2);
    /* Autocommit: a failed write leaves the index as it was. */
    for (nth = 1; nth < 300; nth++) {
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, "INSERT INTO t SELECT x + 1000, 3, 'q', NULL FROM generate_series(1, 40) AS s(x)", &s);
        if (status == DB_OK) status = db_execute(s);
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        CHECK(db_integrity_check(db) == DB_OK);
        if (status == DB_OK) break;
        scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE a = 3", DB_INTEGER, 12);
        failures++;
    }
    CHECK(nth < 300);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE a = 3", DB_INTEGER, 52);
    expect_error(db, "CREATE INDEX t_a ON t (b)", DB_CONSTRAINT);
    expect_error(db, "CREATE INDEX t ON t (b)", DB_CONSTRAINT);
    expect_error(db, "CREATE INDEX x ON t (missing)", DB_NOT_FOUND);
    expect_error(db, "CREATE INDEX x ON t (a, a)", DB_CONSTRAINT);
    expect_error(db, "DROP INDEX missing", DB_NOT_FOUND);
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE t DROP COLUMN a");
    execute(db, "ROLLBACK");
    execute(db, "DROP INDEX IF EXISTS missing");
    execute(db, "CREATE INDEX IF NOT EXISTS t_a ON t (b)");
    execute(db, "CREATE UNIQUE INDEX t_u ON t (u)");
    expect_error(db, "INSERT INTO t VALUES (999, 1, 'x', 1)", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE t DROP CONSTRAINT t_u", DB_NOT_FOUND);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.table_constraints WHERE table_name = 't'",
           DB_INTEGER, 1);
    /* A prepared query that reads an index must be prepared again once it is dropped. */
    s = prepare(db, "SELECT COUNT(*) FROM t WHERE a = 1");
    execute(db, "DROP INDEX t_a");
    CHECK(db_execute(s) == DB_STATE);
    db_finalize(s);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE a = 1", DB_INTEGER, 12);
    execute(db, "VACUUM");
    CHECK(db_integrity_check(db) == DB_OK);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* Index definitions are logged (a table created in the same transaction
     * carries its indexes in its own record) and rebuilt when loading. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "BEGIN");
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, a INT, b INT)");
    execute(db, "CREATE INDEX t_a ON t (a)");
    execute(db, "INSERT INTO t SELECT x, x % 4, x FROM generate_series(1, 100) AS s(x)");
    execute(db, "CREATE INDEX t_b ON t (b)");
    execute(db, "DROP INDEX t_b");
    execute(db, "COMMIT");
    execute(db, "CREATE UNIQUE INDEX t_ub ON t (b)");
    execute(db, "BEGIN");
    execute(db, "CREATE INDEX t_ab ON t (a, b)");
    execute(db, "DELETE FROM t WHERE a = 0");
    execute(db, "COMMIT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.indexes", DB_INTEGER, 4);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE a = 1", DB_INTEGER, 25);
    expect_error(db, "INSERT INTO t VALUES (500, 1, 7)", DB_CONSTRAINT);
    execute(db, "DROP INDEX t_ab");
    execute(db, "CHECKPOINT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.indexes", DB_INTEGER, 2);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE a = 2", DB_INTEGER, 25);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("index allocation failures checked: %lu\n", (unsigned long)failures);
}

/* Every structure a setting or CREATE INDEX can choose, under allocation
 * failures: each statement fails cleanly or succeeds, leaks nothing, and
 * leaves the indexes whole; the results match the default structures'. */
/* One statement under the fault allocator's current setting: its status. */
static db_status_t run_status(db_t *db, const char *sql)
{
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    s = NULL;
    status = db_prepare(db, sql, &s);
    if (status == DB_OK) status = db_execute(s);
    if (status == DB_OK) {
        while ((status = db_next(s, &b)) == DB_ROW) {}
        if (status == DB_DONE) status = DB_OK;
    }
    db_finalize(s);
    return status;
}

/* A failing allocation during a snapshot check must never turn a stale
 * reference into a commit. Exercise both directions and deferred COMMIT. */
static void test_snapshot_reference_faults(void)
{
    db_config_t config;
    db_t *db;
    db_session_t *a, *b;
    db_status_t status;
    fault_allocator_t fault;
    size_t mode, nth, calls, failures;
    failures = 0;
    db_config_init(&config);
    config.allocate = fault_allocate;
    config.release = fault_release;
    config.allocator_user = &fault;
    for (mode = 0; mode < 3; mode++) {
        for (nth = 1; nth <= 512; nth++) {
            memset(&fault, 0, sizeof(fault));
            db = open_db(&config);
            execute(db, "CREATE TABLE p(id INT PRIMARY KEY)");
            execute(db, "CREATE TABLE c(id INT PRIMARY KEY, pid INT REFERENCES p(id) DEFERRABLE)");
            execute(db, "INSERT INTO p VALUES(1),(2)");
            CHECK(db_session_new(db, &a) == DB_OK && db_session_new(db, &b) == DB_OK);
            CHECK(db_session_use(db, a) == DB_OK);
            execute(db, "BEGIN ISOLATION LEVEL REPEATABLE READ");
            CHECK(row_count(db, "SELECT id FROM p") == 2);
            CHECK(db_session_use(db, b) == DB_OK);
            if (mode == 1) execute(db, "INSERT INTO c VALUES(1,1)");
            else execute(db, "DELETE FROM p WHERE id=1");
            CHECK(db_session_use(db, a) == DB_OK);
            if (mode == 2) {
                execute(db, "SET CONSTRAINTS ALL DEFERRED");
                execute(db, "INSERT INTO c VALUES(1,1)");
            }
            fault.calls = 0;
            fault.fail_at = nth;
            status = run_status(db, mode == 2 ? "COMMIT" :
                                    mode == 1 ? "DELETE FROM p WHERE id=1" : "INSERT INTO c VALUES(1,1)");
            calls = fault.calls;
            fault.fail_at = 0;
            CHECK(status == DB_NOMEM || status == DB_CONSTRAINT);
            /* A child committed after the snapshot still references the
             * key: a violation, as PostgreSQL reports it. */
            if (status == DB_CONSTRAINT)
                CHECK(!strcmp(db_last_error(db)->sqlstate, mode == 1 ? "23503" : "40001"));
            (void)run_status(db, "ROLLBACK");
            CHECK(db_session_use(db, NULL) == DB_OK);
            CHECK(db_session_free(db, a) == DB_OK && db_session_free(db, b) == DB_OK);
            CHECK(row_count(db, "SELECT id FROM p WHERE id=1") == (mode == 1 ? 1u : 0u));
            CHECK(row_count(db, "SELECT id FROM c") == (mode == 1 ? 1u : 0u));
            CHECK(db_integrity_check(db) == DB_OK);
            close_db(db);
            CHECK(!fault.blocks && !fault.bytes);
            if (calls < nth) break;
            failures++;
        }
        CHECK(nth <= 512);
    }
    printf("snapshot reference allocation failures checked: %lu\n", (unsigned long)failures);
}

/* Force failures while constructing and intersecting lazy candidate
 * sources. A successful fallback must still return exactly the three
 * highest matching IDs. Retry the same prepared query after each fault. */
static db_status_t read_hybrid_ids(db_stmt_t *s)
{
    const db_batch_t *b;
    db_status_t status;
    size_t seen, i;
    seen = 0;
    status = db_execute(s);
    if (status != DB_OK) return status;
    while ((status = db_next(s, &b)) == DB_ROW)
        for (i = 0; i < b->row_count; i++) {
            CHECK(seen < 3 && b->columns[0].valid[i]);
            CHECK(b->columns[0].integers[i] == 19 - 2 * (long)seen);
            seen++;
        }
    if (status == DB_DONE) CHECK(seen == 3);
    return status;
}

static void test_hybrid_faults(void)
{
    db_t *db;
    db_stmt_t *s;
    db_config_t config;
    fault_allocator_t fault;
    db_status_t status;
    size_t nth, calls;
    db_config_init(&config);
    config.allocate = fault_allocate;
    config.release = fault_release;
    config.allocator_user = &fault;
    for (nth = 1; nth <= 2048; nth++) {
        memset(&fault, 0, sizeof(fault));
        db = open_db(&config);
        execute(db, "SET hybrid_search=on");
        execute(db, "CREATE TABLE items(id INT PRIMARY KEY, price INT, body TEXT, geo TEXT, v VECTOR(2))");
        execute(db, "INSERT INTO items SELECT i,i,CASE WHEN MOD(i,2)=1 THEN 'bike' ELSE 'car' END,"
                    "'POINT(1 1)','[1,2]' FROM generate_series(1,40) AS q(i)");
        execute(db, "CREATE INDEX prices ON items(price)");
        execute(db, "CREATE INDEX terms ON items USING gin(to_tsvector('simple',body))");
        execute(db, "CREATE INDEX points ON items USING rtree(geo)");
        s = prepare(db, "SELECT id FROM items WHERE price<=20 AND "
                        "to_tsvector('simple',body) @@ to_tsquery('simple','bike') "
                        "AND ST_Within(geo,ST_MakeEnvelope(0,0,2,2)) ORDER BY v <-> '[0,0]', id DESC LIMIT 3");
        fault.calls = 0;
        fault.fail_at = nth;
        status = read_hybrid_ids(s);
        calls = fault.calls;
        fault.fail_at = 0;
        CHECK(status == DB_DONE || status == DB_NOMEM);
        db_reset(s);
        CHECK(read_hybrid_ids(s) == DB_DONE);
        db_finalize(s);
        CHECK(db_integrity_check(db) == DB_OK);
        close_db(db);
        CHECK(!fault.blocks && !fault.bytes);
        if (calls < nth) break;
    }
    CHECK(nth <= 2048);
    printf("hybrid search allocation failures checked: %lu\n", (unsigned long)(nth - 1));
}

/* The schedulers (concurrency.c) under allocation failures: two sessions
 * park, write the same rows and keys, commit and return, an allocation
 * failing anywhere on the way; every statement fails cleanly or does its
 * work, the database stays whole, and nothing leaks. */
static void test_scheduler_faults(void)
{
    static const char *const modes[] = {
        "SET concurrency_control = pessimistic", "SET concurrency_control = optimistic",
        "SET concurrency_control = 'adaptive(hot=1)'", "SET concurrency_control = pessimistic",
        "SET max_pred_locks_per_relation = 3", "SET concurrency_control = pessimistic"
    };
    /* The sixth: row locks (SELECT ... FOR UPDATE and the others) taken,
     * shared, skipped, released by ROLLBACK TO, met by writes. */
    static const char *const lock_steps[] = {
        "BEGIN", "SELECT id FROM acct WHERE id = 3 FOR UPDATE", "SELECT id FROM acct WHERE id BETWEEN 10 AND 20 FOR SHARE",
        "*b", "BEGIN", "SELECT id FROM acct WHERE id BETWEEN 15 AND 25 FOR SHARE",
        "SELECT id FROM acct WHERE id <= 5 ORDER BY id LIMIT 3 FOR UPDATE SKIP LOCKED",
        "UPDATE acct SET v = v + 1 WHERE id = 30", "SELECT id FROM acct WHERE id = 3 FOR UPDATE NOWAIT",
        "*a", "SAVEPOINT s", "SELECT id FROM acct WHERE id BETWEEN 40 AND 60 FOR KEY SHARE", "ROLLBACK TO s",
        "UPDATE acct SET v = v + 1 WHERE id = 3", "COMMIT", "*b", "SELECT id FROM acct WHERE id = 3 FOR UPDATE",
        "COMMIT"
    };
    /* The fifth: two SERIALIZABLE transactions whose reads and writes
     * cross (ssi.c): key and table holds, edges, a pivot's COMMIT. */
    static const char *const serial_steps[] = {
        "BEGIN ISOLATION LEVEL SERIALIZABLE", "SELECT v FROM acct WHERE id = 3", "SELECT v FROM acct WHERE k = 'k4'",
        "SELECT count(*) FROM acct WHERE v > 0", "*b", "BEGIN ISOLATION LEVEL SERIALIZABLE",
        "SELECT sum(v) FROM acct WHERE id BETWEEN 1 AND 10", "SELECT v FROM acct WHERE id IN (7, 8, 9, 11)",
        "UPDATE acct SET v = v + 1 WHERE id = 3",
        "INSERT INTO acct SELECT x, 'n' || CAST(x AS TEXT), 0 FROM generate_series(1000, 1020) AS s(x)",
        "*a", "UPDATE acct SET v = v + 1 WHERE id = 5", "COMMIT", "*b", "SELECT v FROM acct WHERE id = 5", "COMMIT"
    };
    /* The last mode: a REPEATABLE READ snapshot while b commits, then its
     * reads, writes and commit onto the later rows. */
    static const char *const snapshot_steps[] = {
        "BEGIN ISOLATION LEVEL REPEATABLE READ", "SELECT count(*) FROM acct", "*b",
        "UPDATE acct SET v = v + 1 WHERE id <= 30",
        "INSERT INTO acct SELECT x, 'n' || CAST(x AS TEXT), 0 FROM generate_series(1000, 1040) AS s(x)",
        "BEGIN", "UPDATE acct SET v = v + 1 WHERE id BETWEEN 60 AND 70", "DELETE FROM acct WHERE id = 1040",
        "COMMIT", "*a", "SELECT sum(v) FROM acct", "UPDATE acct SET v = v + 1 WHERE id = 90",
        "INSERT INTO acct SELECT x, 'p' || CAST(x AS TEXT), 0 FROM generate_series(3000, 3010) AS s(x)",
        "UPDATE acct SET v = v + 1 WHERE id = 5", "COMMIT"
    };
    static const char *const steps[] = {
        "BEGIN", "UPDATE acct SET v = v + 1 WHERE id <= 30",
        "INSERT INTO acct SELECT x, 'n' || CAST(x AS TEXT), 0 FROM generate_series(1000, 1060) AS s(x)",
        "*b", "BEGIN", "UPDATE acct SET v = v + 1 WHERE id BETWEEN 20 AND 50",
        "INSERT INTO acct SELECT x, 'n' || CAST(x AS TEXT), 0 FROM generate_series(1050, 1100) AS s(x)",
        "INSERT INTO acct SELECT x, 'm' || CAST(x AS TEXT), 0 FROM generate_series(2000, 2040) AS s(x)",
        "COMMIT", "*a", "UPDATE acct SET v = v + 1 WHERE id = 1", "COMMIT"
    };
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_session_t *a, *b;
    size_t m, i, nth, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    diagnostic_db = db;
    execute(db, "CREATE TABLE acct(id INT PRIMARY KEY, k TEXT UNIQUE, v INT)");
    execute(db, "INSERT INTO acct SELECT x, 'k' || CAST(x AS TEXT), 0 FROM generate_series(1, 100) AS s(x)");
    CHECK(db_session_new(db, &a) == DB_OK && db_session_new(db, &b) == DB_OK);
    failures = 0;
    for (m = 0; m < sizeof(modes) / sizeof(*modes); m++) {
        CHECK(db_session_use(db, a) == DB_OK);
        execute(db, modes[m]);
        CHECK(db_session_use(db, b) == DB_OK);
        execute(db, modes[m]);
        for (nth = 1; nth < 4000; nth += 1 + nth / 16) {
            size_t calls, count;
            const char *const *list;
            db_status_t status;
            list = m == 3 ? snapshot_steps : m == 4 ? serial_steps : m == 5 ? lock_steps : steps;
            count = m == 3 ? sizeof(snapshot_steps) / sizeof(*snapshot_steps) :
                    m == 4 ? sizeof(serial_steps) / sizeof(*serial_steps) :
                    m == 5 ? sizeof(lock_steps) / sizeof(*lock_steps) : sizeof(steps) / sizeof(*steps);
            fault.calls = 0;
            fault.fail_at = nth;
            CHECK(db_session_use(db, a) == DB_OK || db_last_error(db)->code == DB_NOMEM);
            for (i = 0; i < count; i++) {
                const char *step;
                step = list[i];
                if (step[0] == '*') {
                    status = db_session_use(db, step[1] == 'a' ? a : b);
                    CHECK(status == DB_OK || status == DB_NOMEM || status == DB_BUSY);
                    continue;
                }
                status = run_status(db, step);
                CHECK(status == DB_OK || status == DB_NOMEM || status == DB_BUSY || status == DB_CONSTRAINT ||
                      status == DB_STATE);
            }
            calls = fault.calls;
            fault.fail_at = 0;
            /* Whatever is still open ends. */
            for (i = 0; i < 2; i++) {
                CHECK(db_session_use(db, i ? b : a) == DB_OK);
                (void)run_status(db, "ROLLBACK");
            }
            CHECK(db_session_use(db, NULL) == DB_OK);
            CHECK(db_integrity_check(db) == DB_OK);
            execute(db, "DELETE FROM acct WHERE id >= 1000");
            if (calls < nth) break;
            failures++;
        }
        CHECK(nth < 4000);
    }
    CHECK(db_session_use(db, NULL) == DB_OK);
    CHECK(db_session_free(db, a) == DB_OK && db_session_free(db, b) == DB_OK);
    CHECK(db_integrity_check(db) == DB_OK);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("scheduler allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_index_structures(void)
{
    static const char *const orders[] = {
        "auto", "array", "ab", "ab(a=2,b=3)", "weight_balanced(delta=2.5,gamma=1.5)", "randomized", "treap", "avl",
        "chromatic", "chromatic(deferred=on,routers=inline)", "none"
    };
    static const char *const maps[] = {
        "swiss", "robin_hood", "cuckoo(ways=3,slots=2,stash=0)", "open(probe=quadratic,discipline=lcfs)",
        "coalesced(insertion=early,address=70)", "linear(split=overflow,bucket=4,load=60)", "extendible(bucket=3)"
    };
    static const char *const reads[] = {
        "SELECT CAST(COUNT(*) AS INT) FROM t WHERE a BETWEEN 3 AND 9",
        "SELECT CAST(SUM(id) AS INT) FROM (SELECT id FROM t ORDER BY a DESC, id LIMIT 7) AS x",
        "SELECT CASE WHEN MIN(b) < MAX(b) THEN 1 ELSE 0 END FROM t",
        "SELECT CAST(COUNT(*) AS INT) FROM t WHERE b LIKE 'k1%'",
        "SELECT CAST(COUNT(*) AS INT) FROM t WHERE a IN (2, 4, 8)"
    };
    static const char *const writes[] = {
        "INSERT INTO t SELECT x, x % 13, 'k' || CAST(x AS TEXT), x FROM generate_series(200, 260) AS s(x)",
        "UPDATE t SET a = a + 1 WHERE id % 3 = 0",
        "DELETE FROM t WHERE id % 7 = 0",
        "ALTER INDEX t_a SET (order = 'avl')",
        "ALTER INDEX t_b RENAME TO t_b2"
    };
    static const char *const grouped[] = {
        "SELECT CAST(COUNT(*) AS INT) FROM (SELECT a, COUNT(*) FROM t GROUP BY a) AS g",
        "SELECT CAST(COUNT(DISTINCT b) AS INT) FROM t",
        "SELECT CAST(COUNT(*) AS INT) FROM t JOIN t AS u ON u.a = t.id",
        "SELECT CAST(COUNT(*) AS INT) FROM (SELECT a FROM t UNION SELECT u FROM t) AS s"
    };
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t i, k, nth, before, failures;
    long expected[sizeof(grouped) / sizeof(*grouped)], expected_reads[sizeof(reads) / sizeof(*reads)];
    char sql[400];
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    diagnostic_db = db;
    /* The reads go to the indexes, not to the column mirrors' cache. */
    execute(db, "SET columnar_scans = off");
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, a INT, b TEXT, u INT)");
    execute(db, "INSERT INTO t SELECT x, x % 11, 'k' || CAST(x % 37 AS TEXT), x % 5 FROM generate_series(1, 150) AS s(x)");
    for (i = 0; i < sizeof(reads) / sizeof(*reads); i++) expected_reads[i] = scalar_integer(db, reads[i]);
    for (i = 0; i < sizeof(grouped) / sizeof(*grouped); i++) expected[i] = scalar_integer(db, grouped[i]);
    failures = 0;
    for (k = 0; k < sizeof(orders) / sizeof(*orders); k++) {
        sprintf(sql, "CREATE INDEX t_a ON t (a) WITH (order = '%s', map = '%s')", orders[k],
                k % 3 == 0 ? "swiss" : k % 3 == 1 ? "robin_hood" : "open(probe=double)");
        execute(db, sql);
        sprintf(sql, "CREATE INDEX t_b ON t (b) WITH (order = '%s')", orders[(k + 3) % (sizeof(orders) / sizeof(*orders))]);
        execute(db, sql);
        /* The views built first: a read keeps the view it built. */
        for (i = 0; i < sizeof(reads) / sizeof(*reads); i++) CHECK(scalar_integer(db, reads[i]) == expected_reads[i]);
        for (i = 0; i < sizeof(reads) / sizeof(*reads); i++) {
            for (nth = 1; nth < 400; nth++) {
                before = fault.bytes;
                fault.calls = 0; fault.fail_at = nth;
                s = NULL;
                status = db_prepare(db, reads[i], &s);
                if (status == DB_OK) status = db_execute(s);
                if (status == DB_OK) {
                    while ((status = db_next(s, &b)) == DB_ROW) {}
                    if (status == DB_DONE) status = DB_OK;
                }
                fault.fail_at = 0;
                db_finalize(s);
                CHECK(status == DB_NOMEM || status == DB_OK);
                CHECK(before == fault.bytes);
                if (status == DB_OK && fault.calls < nth) break;
                failures++;
            }
            CHECK(nth < 400);
            CHECK(scalar_integer(db, reads[i]) == expected_reads[i]);
        }
        for (i = 0; i < sizeof(writes) / sizeof(*writes); i++) {
            /* Every allocation point at first, then every few. */
            for (nth = 1; nth < 6000; nth += 1 + nth / 24) {
                size_t write_calls;
                before = fault.bytes;
                execute(db, "BEGIN");
                /* The views current first: writes then only note slots. */
                (void)scalar_integer(db, reads[0]);
                (void)scalar_integer(db, reads[3]);
                fault.calls = 0; fault.fail_at = nth;
                s = NULL;
                status = db_prepare(db, writes[i], &s);
                if (status == DB_OK) status = db_execute(s);
                fault.fail_at = 0;
                write_calls = fault.calls;
                db_finalize(s);
                CHECK(status == DB_NOMEM || status == DB_OK);
                if (status == DB_OK) {
                    /* Readers take the noted pairs in, under failures too. */
                    fault.calls = 0; fault.fail_at = nth;
                    s = NULL;
                    if (db_prepare(db, reads[1], &s) == DB_OK && db_execute(s) == DB_OK)
                        while (db_next(s, &b) == DB_ROW) {}
                    fault.fail_at = 0;
                    db_finalize(s);
                }
                CHECK(db_integrity_check(db) == DB_OK);
                execute(db, "ROLLBACK");
                /* The views keep the notes the undo made: no byte count
                 * to compare; closing the database finds any leak. */
                (void)before;
                CHECK(db_integrity_check(db) == DB_OK);
                if (status == DB_OK && write_calls < nth) break;
                failures++;
            }
            CHECK(nth < 6000);
        }
        for (i = 0; i < sizeof(reads) / sizeof(*reads); i++) CHECK(scalar_integer(db, reads[i]) == expected_reads[i]);
        execute(db, "DROP INDEX t_a");
        execute(db, "DROP INDEX t_b");
    }
    for (k = 0; k < sizeof(maps) / sizeof(*maps); k++) {
        sprintf(sql, "SET join_map = '%s'", maps[k]);
        execute(db, sql);
        sprintf(sql, "SET group_map = '%s'", maps[(k + 2) % (sizeof(maps) / sizeof(*maps))]);
        execute(db, sql);
        sprintf(sql, "SET distinct_map = '%s'", maps[(k + 4) % (sizeof(maps) / sizeof(*maps))]);
        execute(db, sql);
        for (i = 0; i < sizeof(grouped) / sizeof(*grouped); i++) {
            for (nth = 1; nth < 6000; nth += 1 + nth / 24) {
                before = fault.bytes;
                fault.calls = 0; fault.fail_at = nth;
                s = NULL;
                status = db_prepare(db, grouped[i], &s);
                if (status == DB_OK) status = db_execute(s);
                if (status == DB_OK) {
                    while ((status = db_next(s, &b)) == DB_ROW) {}
                    if (status == DB_DONE) status = DB_OK;
                }
                fault.fail_at = 0;
                db_finalize(s);
                CHECK(status == DB_NOMEM || status == DB_OK);
                CHECK(before == fault.bytes);
                if (status == DB_OK && fault.calls < nth) break;
                failures++;
            }
            CHECK(nth < 6000);
            CHECK(scalar_integer(db, grouped[i]) == expected[i]);
        }
    }
    /* UNIQUE keys in each map that promises its room. */
    for (k = 0; k < 3; k++) {
        sprintf(sql, "SET unique_map = '%s'", maps[k == 2 ? 3 : k]);
        execute(db, sql);
        for (nth = 1; nth < 6000; nth += 1 + nth / 24) {
            before = fault.bytes;
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, "CREATE TABLE q AS SELECT id, b FROM t", &s);
            if (status == DB_OK) status = db_execute(s);
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            if (status == DB_OK) {
                fault.calls = 0; fault.fail_at = nth;
                s = NULL;
                status = db_prepare(db, "ALTER TABLE q ADD UNIQUE (id, b)", &s);
                if (status == DB_OK) status = db_execute(s);
                fault.fail_at = 0;
                db_finalize(s);
                CHECK(status == DB_NOMEM || status == DB_OK);
                CHECK(db_integrity_check(db) == DB_OK);
                execute(db, "DROP TABLE q");
            }
            CHECK(before == fault.bytes);
            if (status == DB_OK && fault.calls < nth) break;
            failures++;
        }
        CHECK(nth < 6000);
    }
    /* auto: a large view's array becomes an (a,b)-tree under churn,
     * strings and all, failing allocations anywhere on the way. */
    execute(db, "CREATE TABLE big(id INT PRIMARY KEY, a INT, b TEXT)");
    execute(db, "INSERT INTO big SELECT x, x % 1000, 'v' || CAST(x % 777 AS TEXT) FROM generate_series(1, 5000) AS s(x)");
    execute(db, "CREATE INDEX big_a ON big (a)");
    execute(db, "CREATE INDEX big_b ON big (b)");
    for (k = 0; k < 14; k++) {
        long want_a, want_b;
        sprintf(sql, "INSERT INTO big VALUES (%lu, %lu, 'w%lu')", (unsigned long)(6000 + k), (unsigned long)(k * 37 % 1000),
                (unsigned long)k);
        execute(db, sql);
        want_a = scalar_integer(db, "SELECT CAST(COUNT(*) AS INT) FROM big WHERE a + 0 BETWEEN 100 AND 400");
        want_b = scalar_integer(db, "SELECT CAST(COUNT(*) AS INT) FROM big WHERE b || '' >= 'v5' AND b || '' < 'w5'");
        for (nth = 1; nth < 6000; nth += 1 + nth / 8) {
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, k % 2 ? "SELECT CAST(COUNT(*) AS INT) FROM big WHERE b >= 'v5' AND b < 'w5'" :
                                "SELECT CAST(COUNT(*) AS INT) FROM big WHERE a BETWEEN 100 AND 400", &s);
            if (status == DB_OK) status = db_execute(s);
            if (status == DB_OK) {
                while ((status = db_next(s, &b)) == DB_ROW) {}
                if (status == DB_DONE) status = DB_OK;
            }
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            if (status == DB_OK && fault.calls < nth) break;
            failures++;
        }
        CHECK(scalar_integer(db, "SELECT CAST(COUNT(*) AS INT) FROM big WHERE a BETWEEN 100 AND 400") == want_a);
        CHECK(scalar_integer(db, "SELECT CAST(COUNT(*) AS INT) FROM big WHERE b >= 'v5' AND b < 'w5'") == want_b);
    }
    /* Failures drop a view, which is built again as the array: clean
     * churn makes both trees, which then take failures of their own. */
    for (k = 0; k < 12; k++) {
        sprintf(sql, "INSERT INTO big VALUES (%lu, %lu, 'x%lu')", (unsigned long)(7000 + k), (unsigned long)(k * 53 % 1000),
                (unsigned long)k);
        execute(db, sql);
        (void)scalar_integer(db, "SELECT CAST(COUNT(*) AS INT) FROM big WHERE a BETWEEN 100 AND 400");
        (void)scalar_integer(db, "SELECT CAST(COUNT(*) AS INT) FROM big WHERE b >= 'v5' AND b < 'w5'");
    }
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM dsadb_indexes WHERE view_structure = 'ab(a=16,b=64)'", DB_INTEGER, 2);
    for (k = 0; k < 4; k++) {
        long want;
        sprintf(sql, "UPDATE big SET a = a + 1, b = b || 'z' WHERE id %% 97 = %lu", (unsigned long)k);
        execute(db, sql);
        want = scalar_integer(db, "SELECT CAST(COUNT(*) AS INT) FROM big WHERE b || '' >= 'v5' AND b || '' < 'w5'");
        for (nth = 1; nth < 6000; nth += 1 + nth / 8) {
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, "SELECT CAST(COUNT(*) AS INT) FROM big WHERE b >= 'v5' AND b < 'w5'", &s);
            if (status == DB_OK) status = db_execute(s);
            if (status == DB_OK) {
                while ((status = db_next(s, &b)) == DB_ROW) {}
                if (status == DB_DONE) status = DB_OK;
            }
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            if (status == DB_OK && fault.calls < nth) break;
            failures++;
        }
        CHECK(scalar_integer(db, "SELECT CAST(COUNT(*) AS INT) FROM big WHERE b >= 'v5' AND b < 'w5'") == want);
    }
    CHECK(db_integrity_check(db) == DB_OK);
    expect_error(db, "SET unique_map = 'cuckoo'", DB_RANGE);
    expect_error(db, "SET index_order = 'ab(a=3,b=4)'", DB_RANGE);
    expect_error(db, "CREATE INDEX x ON t (a) WITH (map = 'linear')", DB_RANGE);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("index structure allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_sql_extras(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(a INT, b INT)");
    execute(db, "INSERT INTO t VALUES (1, 2), (3, 4), (5, NULL)");
    execute(db, "CREATE TABLE u(x INT, y INT)");
    execute(db, "INSERT INTO u VALUES (1, 2), (5, 6), (NULL, 4)");
    /* Row-valued IN subqueries under three-valued logic. */
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE (a, b) IN (SELECT x, y FROM u)", DB_INTEGER, 1);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE (a, b) NOT IN (SELECT x, y FROM u)", DB_INTEGER, 0);
    scalar(db, "SELECT (3, 4) IN (SELECT x, y FROM u)", DB_NULL, 0);
    scalar(db, "SELECT (3, 5) IN (SELECT x, y FROM u)", DB_BOOLEAN, 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE (a, a + 1) IN (SELECT x, y FROM u WHERE x = t.a)",
           DB_INTEGER, 2);
    expect_error(db, "SELECT (1, 2) IN (SELECT x FROM u)", DB_TYPE);
    /* Column names for a table, view or WITH query in FROM. */
    scalar(db, "SELECT SUM(c * d) FROM t AS x(c, d)", DB_BIGINT, 14);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t x(c) JOIN u AS v(p, q) ON x.c = v.p", DB_INTEGER, 2);
    expect_error(db, "SELECT * FROM t AS x(c, d, e)", DB_LIMIT);
    /* EXTRACT fields, CAST to VARCHAR(n) and CHAR(n). */
    scalar(db, "SELECT CAST(EXTRACT(DOW FROM DATE '2026-12-13') * 1000 + "
               "EXTRACT(CENTURY FROM DATE '2001-01-01') * 10 + EXTRACT(MILLENNIUM FROM DATE '2000-12-31') AS INTEGER)",
           DB_INTEGER, 212);
    scalar(db, "SELECT EXTRACT(EPOCH FROM TIMESTAMP '1970-01-02 00:00:01.5') = 86401.5", DB_BOOLEAN, 1);
    scalar(db, "SELECT CAST('abcdef' AS VARCHAR(3)) = 'abc' AND CAST('ab' AS CHAR(4)) || '|' = 'ab  |'",
           DB_BOOLEAN, 1);
    /* READ ONLY transactions refuse writes; SET TRANSACTION comes first. */
    execute(db, "START TRANSACTION ISOLATION LEVEL SERIALIZABLE, READ ONLY");
    expect_error(db, "INSERT INTO t VALUES (7, 8)", DB_STATE);
    execute(db, "COMMIT");
    execute(db, "BEGIN");
    execute(db, "SET TRANSACTION READ ONLY");
    expect_error(db, "DELETE FROM t", DB_STATE);
    execute(db, "ROLLBACK");
    execute(db, "BEGIN READ WRITE");
    CHECK(execute(db, "INSERT INTO t VALUES (7, 8)") == 1);
    expect_error(db, "SET TRANSACTION READ ONLY", DB_STATE);
    execute(db, "ROLLBACK");
    failures = 0;
    for (nth = 1; nth < 200; nth++) {
        before = fault.bytes;
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, "SELECT a, (a, b) IN (SELECT x, y FROM u WHERE y > r.a - 10) FROM t AS r(a, b)", &s);
        if (status == DB_OK) status = db_execute(s);
        if (status == DB_OK) {
            while ((status = db_next(s, &b)) == DB_ROW) {}
            if (status == DB_DONE) status = DB_OK;
        }
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        CHECK(before == fault.bytes);
        if (status == DB_OK && fault.calls < nth) break;
        failures++;
    }
    CHECK(nth < 200);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("row membership allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_deferred_constraints(void)
{
    char dir[] = "dsadb-test-deferred-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE a(id INT PRIMARY KEY, b_id INT)");
    execute(db, "CREATE TABLE b(id INT PRIMARY KEY, a_id INT REFERENCES a DEFERRABLE INITIALLY DEFERRED)");
    execute(db, "ALTER TABLE a ADD CONSTRAINT a_b FOREIGN KEY (b_id) REFERENCES b DEFERRABLE");
    /* A cycle needs one deferred side. */
    execute(db, "BEGIN");
    execute(db, "INSERT INTO b VALUES (1, 1)");
    execute(db, "INSERT INTO a VALUES (1, 1)");
    execute(db, "COMMIT");
    /* A violation at COMMIT rolls the transaction back. */
    execute(db, "BEGIN");
    execute(db, "INSERT INTO b VALUES (2, 2)");
    expect_error(db, "COMMIT", DB_CONSTRAINT);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM b", DB_INTEGER, 1);
    expect_error(db, "ROLLBACK", DB_STATE);
    /* Outside a transaction deferral does not apply. */
    expect_error(db, "INSERT INTO b VALUES (3, 3)", DB_CONSTRAINT);
    /* SET CONSTRAINTS ... IMMEDIATE checks what is pending, then switches. */
    execute(db, "BEGIN");
    execute(db, "INSERT INTO b VALUES (4, 4)");
    expect_error(db, "SET CONSTRAINTS ALL IMMEDIATE", DB_CONSTRAINT);
    execute(db, "INSERT INTO a VALUES (4, 4)");
    execute(db, "SET CONSTRAINTS b_a_id_fkey IMMEDIATE");
    expect_error(db, "INSERT INTO b VALUES (5, 5)", DB_CONSTRAINT);
    execute(db, "SET CONSTRAINTS a_b DEFERRED");
    execute(db, "INSERT INTO a VALUES (6, 6)");
    execute(db, "SET CONSTRAINTS ALL DEFERRED");
    execute(db, "INSERT INTO b VALUES (6, 6)");
    execute(db, "COMMIT");
    expect_error(db, "BEGIN; SET CONSTRAINTS a_pkey DEFERRED", DB_SYNTAX);
    execute(db, "BEGIN");
    /* A key that is not DEFERRABLE, as PostgreSQL says (42809). */
    expect_error(db, "SET CONSTRAINTS a_pkey DEFERRED", DB_CONSTRAINT);
    expect_error(db, "SET CONSTRAINTS no_such DEFERRED", DB_NOT_FOUND);
    execute(db, "ROLLBACK");
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM a", DB_INTEGER, 3);
    /* A failed allocation during the COMMIT check rolls back too. */
    failures = 0;
    for (nth = 1; nth < 200; nth++) {
        before = fault.bytes;
        execute(db, "BEGIN");
        execute(db, "INSERT INTO b VALUES (7, 7)");
        execute(db, "INSERT INTO a VALUES (7, 7)");
        execute(db, "DELETE FROM a WHERE id = 1");
        execute(db, "INSERT INTO a VALUES (1, 1)");
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, "COMMIT", &s);
        if (status == DB_OK) {
            status = db_execute(s);
            /* A COMMIT that ran and failed has rolled the transaction back. */
            CHECK(status == DB_OK || !db_in_transaction(db));
        }
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        if (status == DB_OK) break;
        if (db_in_transaction(db)) execute(db, "ROLLBACK");
        CHECK(before == fault.bytes);
        scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM a", DB_INTEGER, 3);
        failures++;
    }
    CHECK(nth < 200);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM a", DB_INTEGER, 4);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* Deferral is stored with the constraint. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE a(id INT PRIMARY KEY, b_id INT)");
    execute(db, "CREATE TABLE b(id INT PRIMARY KEY, a_id INT REFERENCES a DEFERRABLE INITIALLY DEFERRED)");
    execute(db, "ALTER TABLE a ADD CONSTRAINT a_b FOREIGN KEY (b_id) REFERENCES b DEFERRABLE INITIALLY IMMEDIATE");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.table_constraints "
               "WHERE is_deferrable = 'YES' AND initially_deferred = 'YES'", DB_INTEGER, 1);
    execute(db, "BEGIN");
    execute(db, "INSERT INTO b VALUES (1, 1)");
    expect_error(db, "INSERT INTO a VALUES (1, 2)", DB_CONSTRAINT);
    execute(db, "INSERT INTO a VALUES (1, 1)");
    execute(db, "COMMIT");
    execute(db, "CHECKPOINT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.table_constraints WHERE is_deferrable = 'YES'",
           DB_INTEGER, 2);
    CHECK(db_integrity_check(db) == DB_OK);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("deferred constraint allocation failures checked: %lu\n", (unsigned long)failures);
}

static void regex_sweep_db(fault_allocator_t *fault, db_config_t *config, db_t **out)
{
    db_t *db;
    (void)fault;
    db = open_db(config);
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY, name TEXT, mail TEXT)");
    execute(db, "INSERT INTO p VALUES (1, 'Ada Lovelace', 'ada@example'), (2, 'Anna', 'anna@math'), (3, 'Bob', NULL)");
    *out = db;
}

static void test_regex(void)
{
    char dir[] = "dsadb-test-regex-XXXXXX", path[160], sql[2048];
    db_config_t config;
    fault_allocator_t fault;
    db_memory_stats_t stats;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t nth, failures, used;
    int i;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    regex_sweep_db(&fault, &config, &db);
    /* The five functions, with flags, groups, occurrences and NULLs. */
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM p WHERE name LIKE_REGEX '^A'", DB_INTEGER, 2);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM p WHERE name LIKE_REGEX '^a' FLAG 'i'", DB_INTEGER, 2);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM p WHERE mail NOT LIKE_REGEX 'example$'", DB_INTEGER, 1);
    scalar(db, "SELECT SUM(OCCURRENCES_REGEX('[aeiou]' FLAG 'i' IN name)) FROM p", DB_BIGINT, 9);
    scalar(db, "SELECT POSITION_REGEX(AFTER '@' IN mail) FROM p WHERE id = 2", DB_INTEGER, 6);
    scalar(db, "SELECT SUBSTRING_REGEX('@(.+)$' IN mail GROUP 1) = 'math' FROM p WHERE id = 2", DB_BOOLEAN, 1);
    scalar(db, "SELECT TRANSLATE_REGEX('(\\w+) (\\w+)' IN name WITH '$2, $1') = 'Lovelace, Ada' FROM p WHERE id = 1",
           DB_BOOLEAN, 1);
    scalar(db, "SELECT TRANSLATE_REGEX('a' FLAG 'i' IN name WITH '_' OCCURRENCE 2) = 'Ad_ Lovelace' FROM p "
               "WHERE id = 1", DB_BOOLEAN, 1);
    scalar(db, "SELECT SUBSTRING_REGEX('x' IN name) FROM p WHERE id = 1", DB_NULL, 0);
    scalar(db, "SELECT POSITION_REGEX('é' IN 'été' OCCURRENCE 2)", DB_INTEGER, 3);
    scalar(db, "SELECT POSITION_REGEX('é' IN 'été' USING OCTETS OCCURRENCE 2)", DB_INTEGER, 4);
    scalar(db, "SELECT 'ÉTÉ' LIKE_REGEX '^\\p{Lu}+$' AND 'été' LIKE_REGEX '^ÉTÉ$' FLAG 'i'", DB_BOOLEAN, 1);
    scalar(db, "SELECT REGEXP_COUNT('banana', 'an') * 10 + REGEXP_INSTR('banana', 'an', 1, 2, 1)", DB_INTEGER, 26);
    /* Back-references use the backtracking executor. */
    scalar(db, "SELECT 'abcabc' LIKE_REGEX '^(abc)\\1$' AND NOT 'abcabd' LIKE_REGEX '^(abc)\\1$'", DB_BOOLEAN, 1);
    scalar(db, "SELECT OCCURRENCES_REGEX('(a*)*\\1' IN 'aaa') > 0", DB_BOOLEAN, 1);
    expect_error(db, "SELECT 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' LIKE_REGEX '^(x?)(a|a)*\\1b'", DB_LIMIT);
    scalar(db, "SELECT 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' LIKE_REGEX '^(x?)(a|a)*b'", DB_BOOLEAN, 0);
    /* Errors. */
    expect_error(db, "SELECT 'a' LIKE_REGEX '(a'", DB_SYNTAX);
    expect_error(db, "SELECT 'a' LIKE_REGEX 'a' FLAG 'g'", DB_SYNTAX);
    expect_error(db, "SELECT 'a' LIKE_REGEX '\\p{IsBasicLatin}'", DB_SYNTAX);
    expect_error(db, "SELECT TRANSLATE_REGEX('a' IN 'a' WITH '$')", DB_SYNTAX);
    expect_error(db, "SELECT SUBSTRING_REGEX('(a)' IN 'a' GROUP 2)", DB_RANGE);
    expect_error(db, "SELECT POSITION_REGEX('a' IN 'a' OCCURRENCE 0)", DB_RANGE);
    expect_error(db, "SELECT OCCURRENCES_REGEX('a' IN 'a' FROM 0)", DB_RANGE);
    expect_error(db, "SELECT OCCURRENCES_REGEX('a' IN 'é' FROM 2 USING OCTETS)", DB_RANGE);
    expect_error(db, "SELECT 'a' LIKE_REGEX 'a{100001}'", DB_LIMIT);
    expect_error(db, "SELECT 'a' LIKE_REGEX '((((a){20}){20}){20}){20}'", DB_LIMIT);
    expect_error(db, "SELECT UNHEX('FF') LIKE_REGEX 'a'", DB_TYPE);
    expect_error(db, "SELECT 1 LIKE_REGEX 'a'", DB_TYPE);
    strcpy(sql, "SELECT 'a' LIKE_REGEX '");
    for (i = 0; i < 250; i++) strcat(sql, "(");
    strcat(sql, "a");
    for (i = 0; i < 250; i++) strcat(sql, ")");
    strcat(sql, "'");
    expect_error(db, sql, DB_LIMIT);
    /* At most 16 compiled patterns stay cached. */
    for (i = 0; i < 20; i++) {
        sprintf(sql, "SELECT 'a5' LIKE_REGEX 'a%d|a5'", i + 100);
        scalar(db, sql, DB_BOOLEAN, 1);
    }
    db_memory_stats(db, &stats);
    used = stats.used;
    for (i = 20; i < 80; i++) {
        sprintf(sql, "SELECT 'a5' LIKE_REGEX 'a%d|a5'", i + 100);
        scalar(db, sql, DB_BOOLEAN, 1);
    }
    db_memory_stats(db, &stats);
    CHECK(stats.used <= used + 1024);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    /* Every allocation failure, from compiling to building results. */
    failures = 0;
    for (nth = 1; nth < 400; nth++) {
        regex_sweep_db(&fault, &config, &db);
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, "SELECT TRANSLATE_REGEX('(\\w+)@(\\w+)' IN mail WITH '$2 at $1'), "
                                "SUBSTRING_REGEX('[a-z]+' FLAG 'i' IN name OCCURRENCE 2), "
                                "OCCURRENCES_REGEX('a' IN name), POSITION_REGEX(AFTER '(.)\\1' IN name), "
                                "name LIKE_REGEX '\\p{Lu}' FROM p", &s);
        if (status == DB_OK) status = db_execute(s);
        if (status == DB_OK) {
            while ((status = db_next(s, &b)) == DB_ROW) {}
            if (status == DB_DONE) status = DB_OK;
        }
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        close_db(db);
        CHECK(!fault.blocks && !fault.bytes);
        if (status == DB_OK) break;
        failures++;
    }
    CHECK(nth < 400);
    /* Patterns in CHECK constraints and views are kept as SQL text. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE m(id INT PRIMARY KEY, mail TEXT CHECK (mail LIKE_REGEX '^[^@ ]+@[^@ ]+$'))");
    execute(db, "CREATE VIEW domains AS SELECT SUBSTRING_REGEX('@(.*)' IN mail GROUP 1) AS domain FROM m");
    execute(db, "INSERT INTO m VALUES (1, 'x@y')");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    expect_error(db, "INSERT INTO m VALUES (2, 'no at sign')", DB_CONSTRAINT);
    scalar(db, "SELECT domain = 'y' FROM domains", DB_BOOLEAN, 1);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("regular expression allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_search_cycle(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t nth, before, failures;
    const char *walk;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE e(src INT, dst INT)");
    execute(db, "INSERT INTO e VALUES (1, 2), (2, 3), (3, 1), (2, 4)");
    /* The row closing a cycle is returned, marked, and not expanded. */
    scalar(db, "WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT e.dst FROM w JOIN e ON e.src = w.n) "
               "CYCLE n SET c USING p SELECT CAST(COUNT(*) AS INT) FROM w", DB_INTEGER, 5);
    scalar(db, "WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT e.dst FROM w JOIN e ON e.src = w.n) "
               "CYCLE n SET c TO 'Y' DEFAULT 'N' USING p SELECT CAST(COUNT(*) AS INT) FROM w WHERE c = 'Y'",
           DB_INTEGER, 1);
    walk = "WITH RECURSIVE w(n, d) AS (SELECT 1, 0 UNION ALL SELECT e.dst, w.d + 1 FROM w JOIN e ON e.src = w.n) "
           "SEARCH DEPTH FIRST BY n SET o CYCLE n SET c USING p "
           "SELECT STRING_AGG(CAST(n AS TEXT), ',' ORDER BY o) = '1,2,3,1,4' FROM w";
    scalar(db, walk, DB_BOOLEAN, 1);
    scalar(db, "WITH RECURSIVE w(n, d) AS (SELECT 1, 0 UNION ALL SELECT e.dst, w.d + 1 FROM w JOIN e ON e.src = w.n "
               "WHERE w.d < 3) SEARCH BREADTH FIRST BY n SET o "
               "SELECT STRING_AGG(CAST(n AS TEXT), ',' ORDER BY o) = '1,2,3,4,1' FROM w", DB_BOOLEAN, 1);
    /* Views keep the clauses in their text. */
    execute(db, "CREATE VIEW reach AS WITH RECURSIVE w(n) AS (SELECT 1 UNION SELECT e.dst FROM w "
                "JOIN e ON e.src = w.n) CYCLE n SET c USING p SELECT n, c FROM w");
    scalar(db, "SELECT CAST(COUNT(DISTINCT n) AS INT) FROM reach WHERE NOT c", DB_INTEGER, 4);
    expect_error(db, "WITH RECURSIVE w(n) AS (SELECT 1) CYCLE n SET c USING p SELECT * FROM w", DB_SYNTAX);
    expect_error(db, "WITH RECURSIVE w(n) AS (SELECT 1 UNION ALL SELECT n FROM w) CYCLE x SET c USING p "
                     "SELECT * FROM w", DB_NOT_FOUND);
    failures = 0;
    scalar(db, walk, DB_BOOLEAN, 1);
    for (nth = 1; nth < 400; nth++) {
        before = fault.bytes;
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, walk, &s);
        if (status == DB_OK) status = db_execute(s);
        if (status == DB_OK) {
            while ((status = db_next(s, &b)) == DB_ROW) {}
            if (status == DB_DONE) status = DB_OK;
        }
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        CHECK(before == fault.bytes);
        if (status == DB_OK) break;
        failures++;
    }
    CHECK(nth < 400);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("SEARCH and CYCLE allocation failures checked: %lu\n", (unsigned long)failures);
}

static size_t statement_rows(db_stmt_t *s)
{
    const db_batch_t *b;
    db_status_t status;
    size_t count;
    CHECK(db_execute(s) == DB_OK);
    count = 0;
    while ((status = db_next(s, &b)) == DB_ROW) count += b->row_count;
    CHECK(status == DB_DONE);
    db_reset(s);
    return count;
}

static void test_query_extras(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t nth, before, failures, first;
    const char *sql;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, v INT, w TEXT)");
    execute(db, "INSERT INTO t SELECT x, x % 7, CAST(x AS TEXT) FROM generate_series(1, 500) AS g(x)");
    execute(db, "CREATE TABLE u(w TEXT, id INT)");
    execute(db, "INSERT INTO u VALUES ('1', 1), ('x', 900)");
    /* FETCH PERCENT re-counts on every execution, with a bound percentage. */
    s = prepare(db, "SELECT id FROM t ORDER BY id FETCH FIRST ? PERCENT ROWS ONLY");
    CHECK(db_bind_integer(s, 1, 10) == DB_OK);
    CHECK(statement_rows(s) == 50);
    CHECK(statement_rows(s) == 50);
    CHECK(db_bind_decimal(s, 1, "0.5") == DB_OK);
    CHECK(statement_rows(s) == 3);
    CHECK(db_bind_double(s, 1, 99.9) == DB_OK);
    CHECK(statement_rows(s) == 500);
    CHECK(db_bind_integer(s, 1, -1) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_RANGE);
    db_finalize(s);
    execute(db, "INSERT INTO t VALUES (501, 0, '501')");
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM (SELECT v FROM t ORDER BY v FETCH FIRST 1 PERCENT ROWS WITH TIES) q",
           DB_INTEGER, 72);
    expect_error(db, "SELECT id FROM t FETCH FIRST 5 PERCENT ROWS ONLY", DB_SYNTAX);
    /* Unicode simple case mappings and character-set trims. */
    scalar(db, "SELECT UPPER('straße ǆ') = 'STRAßE Ǆ' AND LOWER('İSTANBUL') = 'istanbul' AND "
               "INITCAP('élan 3d-été') = 'Élan 3d-Été'", DB_BOOLEAN, 1);
    scalar(db, "SELECT BTRIM('xyhiyx', 'xy') = 'hi' AND LTRIM('€€a', '€') = 'a' AND RTRIM('a  ') = 'a'",
           DB_BOOLEAN, 1);
    /* CORRESPONDING matches columns by name. */
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM (SELECT * FROM t UNION CORRESPONDING SELECT * FROM u) q",
           DB_INTEGER, 502);
    scalar(db, "SELECT CAST(SUM(id) AS INT) FROM (SELECT * FROM t INTERSECT CORRESPONDING BY (id, w) "
               "SELECT * FROM u) q", DB_INTEGER, 1);
    expect_error(db, "SELECT v FROM t UNION CORRESPONDING SELECT w FROM u", DB_TYPE);
    /* TABLESAMPLE: REPEATABLE samples repeat; plain ones are redrawn. */
    sql = "SELECT id FROM t TABLESAMPLE BERNOULLI (50) REPEATABLE (11)";
    s = prepare(db, sql);
    first = statement_rows(s);
    CHECK(first > 150 && first < 350);
    CHECK(statement_rows(s) == first);
    db_finalize(s);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t TABLESAMPLE SYSTEM (100)", DB_INTEGER, 501);
    expect_error(db, "SELECT id FROM t TABLESAMPLE BERNOULLI (200)", DB_RANGE);
    expect_error(db, "SELECT id FROM (SELECT id FROM t) q TABLESAMPLE BERNOULLI (5)", DB_SYNTAX);
    failures = 0;
    execute(db, "CREATE TABLE small(id INT PRIMARY KEY, w TEXT)");
    execute(db, "INSERT INTO small SELECT x, CAST(x AS TEXT) FROM generate_series(1, 12) AS g(x)");
    sql = "SELECT * FROM (SELECT id, w FROM small TABLESAMPLE BERNOULLI (60) REPEATABLE (5) "
          "UNION ALL CORRESPONDING SELECT * FROM u) q ORDER BY id FETCH FIRST 40 PERCENT ROWS ONLY";
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM (SELECT * FROM (SELECT id, w FROM small TABLESAMPLE BERNOULLI (60) "
               "REPEATABLE (5) UNION ALL CORRESPONDING SELECT * FROM u) q ORDER BY id FETCH FIRST 40 PERCENT ROWS ONLY) r",
           DB_INTEGER, 6);
    for (nth = 1; nth < 400; nth++) {
        before = fault.bytes;
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, sql, &s);
        if (status == DB_OK) status = db_execute(s);
        if (status == DB_OK) {
            while ((status = db_next(s, &b)) == DB_ROW) {}
            if (status == DB_DONE) status = DB_OK;
        }
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        CHECK(before == fault.bytes);
        if (status == DB_OK) break;
        failures++;
    }
    CHECK(nth < 400);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("CORRESPONDING, PERCENT and TABLESAMPLE allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_intervals(void)
{
    char dir[] = "dsadb-test-interval-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_sort_stats_t stats;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t nth, before, failures, rows, i;
    double previous, current;
    const char *sql;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    scalar(db, "SELECT INTERVAL '1-2' YEAR TO MONTH + INTERVAL '10' MONTH = INTERVAL '2' YEAR", DB_BOOLEAN, 1);
    scalar(db, "SELECT DATE '2026-01-31' + INTERVAL '1' MONTH = DATE '2026-02-28'", DB_BOOLEAN, 1);
    scalar(db, "SELECT TIMESTAMP '2026-01-02 00:00:00' - TIMESTAMP '2026-01-01 12:00:00' = INTERVAL '12' HOUR",
           DB_BOOLEAN, 1);
    scalar(db, "SELECT CAST(EXTRACT(MINUTE FROM INTERVAL '1 02:03:04' DAY TO SECOND) AS INTEGER)", DB_INTEGER, 3);
    scalar(db, "SELECT CAST(INTERVAL '90' MINUTE AS TEXT) = '01:30:00'", DB_BOOLEAN, 1);
    expect_error(db, "SELECT INTERVAL '1' DAY + INTERVAL '1' MONTH", DB_TYPE);
    expect_error(db, "SELECT INTERVAL '1-12' YEAR TO MONTH", DB_RANGE);
    /* An external sort orders interval keys. */
    execute(db, "CREATE TABLE iv(id INT, d INTERVAL DAY TO SECOND)");
    execute(db, "INSERT INTO iv SELECT x, CAST(CAST((x * 7919) % 2003 - 1000 AS TEXT) || ' seconds' AS INTERVAL) "
                "FROM generate_series(1, 3000) AS g(x)");
    db_set_sort_memory(db, 4096);
    s = prepare(db, "SELECT EXTRACT(EPOCH FROM d) FROM iv ORDER BY d");
    CHECK(db_execute(s) == DB_OK);
    rows = 0;
    previous = -1e18;
    while ((status = db_next(s, &b)) == DB_ROW) {
        for (i = 0; i < b->row_count; i++) {
            current = strtod(b->columns[0].texts[i].data, NULL);
            CHECK(current >= previous);
            previous = current;
            rows++;
        }
    }
    CHECK(status == DB_DONE && rows == 3000);
    db_sort_stats(s, &stats);
    CHECK(stats.method == DB_SORT_EXTERNAL);
    db_finalize(s);
    db_set_sort_memory(db, 1048576);
    /* Allocation failures from parsing through aggregation. */
    sql = "SELECT SUM(d), AVG(d), MAX(d) - MIN(d), CAST('3 days' AS INTERVAL) * 2, "
          "TIMESTAMP '2026-03-31 10:00:00' - INTERVAL '1' MONTH FROM iv WHERE d > INTERVAL '-10' MINUTE";
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM iv WHERE d > INTERVAL '-10' MINUTE", DB_INTEGER, 2400);
    failures = 0;
    for (nth = 1; nth < 400; nth++) {
        before = fault.bytes;
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, sql, &s);
        if (status == DB_OK) status = db_execute(s);
        if (status == DB_OK) {
            while ((status = db_next(s, &b)) == DB_ROW) {}
            if (status == DB_DONE) status = DB_OK;
        }
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        CHECK(before == fault.bytes);
        if (status == DB_OK) break;
        failures++;
    }
    CHECK(nth < 400);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    /* Interval columns survive the log, a checkpoint and reopening. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY, a INTERVAL YEAR TO MONTH, "
                "b INTERVAL HOUR TO SECOND(2) DEFAULT INTERVAL '5' MINUTE)");
    execute(db, "INSERT INTO p VALUES (1, INTERVAL '-1-6' YEAR TO MONTH, INTERVAL '25:00:00.125' HOUR TO SECOND)");
    execute(db, "INSERT INTO p (id, a) VALUES (2, INTERVAL '999999' MONTH)");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT CAST(b AS TEXT) = '1 01:00:00.13' FROM p WHERE id = 1", DB_BOOLEAN, 1);
    scalar(db, "SELECT b = INTERVAL '300' SECOND AND a = INTERVAL '999999' MONTH FROM p WHERE id = 2", DB_BOOLEAN, 1);
    execute(db, "CHECKPOINT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    scalar(db, "SELECT CAST(EXTRACT(YEAR FROM a) AS INTEGER) FROM p WHERE id = 1", DB_INTEGER, -1);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("interval allocation failures checked: %lu\n", (unsigned long)failures);
}

/* Run sql under allocation failures until it succeeds; nothing may leak. */
/* Kept caches (a session's prepared triggers) may come out of a sweep's
 * last, successful run smaller: an optional allocation failed in it. */
static int sweep_may_shrink;

static size_t sweep(db_t *db, fault_allocator_t *fault, const char *sql, int transaction)
{
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t nth, before, failures;
    failures = 0;
    if (transaction) {
        /* Warm up: the journal and catalog keep the capacity they grow to. */
        execute(db, "BEGIN");
        execute(db, sql);
        execute(db, "ROLLBACK");
    }
    for (nth = 1; nth < 600; nth++) {
        before = fault->bytes;
        if (transaction) execute(db, "BEGIN");
        fault->calls = 0; fault->fail_at = nth;
        s = NULL;
        status = db_prepare(db, sql, &s);
        if (status == DB_OK) status = db_execute(s);
        if (status == DB_OK) {
            while ((status = db_next(s, &b)) == DB_ROW) {}
            if (status == DB_DONE) status = DB_OK;
        }
        fault->fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        if (transaction) execute(db, "ROLLBACK");
        /* A change committed outside a transaction keeps its rows. */
        if (transaction || status != DB_OK)
            CHECK(status == DB_OK && sweep_may_shrink ? fault->bytes <= before : before == fault->bytes);
        if (status == DB_OK) break;
        failures++;
    }
    if (nth >= 600) fprintf(stderr, "sweep stuck: %s (last status %d: %s)\n", sql, (int)status, db_last_error(db)->message);
    CHECK(nth < 600);
    return failures;
}

static void test_sql_functions(void)
{
    char dir[] = "dsadb-test-function-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s, *t;
    const db_batch_t *b;
    const db_error_t *e;
    size_t failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, v INT, w TEXT)");
    execute(db, "INSERT INTO t SELECT x, x % 5, 'w' || CAST(x AS TEXT) FROM generate_series(1, 200) AS g(x)");
    execute(db, "CREATE FUNCTION add(a INT, b INT) RETURNS INT RETURN a + b");
    execute(db, "CREATE FUNCTION label(k INT) RETURNS VARCHAR(10) READS SQL DATA "
                "RETURN (SELECT w FROM t WHERE id = k)");
    execute(db, "CREATE FUNCTION tag(k INT) RETURNS TEXT RETURNS NULL ON NULL INPUT "
                "RETURN COALESCE(label(k), '-') || '/' || CAST(add(k, 1) AS TEXT)");
    /* Arguments may be parameters; each binding is assigned to the function's types. */
    s = prepare(db, "SELECT add(?, v), tag(?) FROM t WHERE id = 7");
    CHECK(db_bind_integer(s, 1, 40) == DB_OK && db_bind_integer(s, 2, 3) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] == 42);
    CHECK(b->columns[1].texts[0].size == 4 && !memcmp(b->columns[1].texts[0].data, "w3/4", 4));
    db_reset(s);
    CHECK(db_bind_null(s, 2) == DB_OK && db_bind_decimal(s, 1, "1.6") == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] == 4 && !b->columns[1].valid[0]);
    db_reset(s);
    CHECK(db_bind_text(s, 1, "x", 1) == DB_OK);
    CHECK(db_execute(s) == DB_TYPE);
    db_finalize(s);
    /* Errors in a body point at the call and name the function. */
    execute(db, "CREATE FUNCTION inv(a INT) RETURNS INT RETURN 1000 / a");
    expect_error(db, "SELECT id, inv(v) FROM t", DB_RANGE);
    e = db_last_error(db);
    CHECK(e->offset == 11 && !strcmp(e->message, "function inv: division by zero"));
    expect_error(db, "CREATE FUNCTION bad(a INT) RETURNS INT RETURN a + nothing", DB_NOT_FOUND);
    CHECK(db_last_error(db)->offset == 50);
    /* A prepared call notices a replaced or dropped function, but not a rolled back one. */
    s = prepare(db, "SELECT CAST(SUM(add(v, 1)) AS INT) FROM t");
    t = prepare(db, "SELECT tag(id) FROM t WHERE id = 2");
    CHECK(statement_rows(s) == 1 && statement_rows(t) == 1);
    execute(db, "BEGIN");
    execute(db, "CREATE OR REPLACE FUNCTION add(a INT, b INT) RETURNS INT RETURN a - b");
    CHECK(db_execute(s) == DB_STATE && db_execute(t) == DB_STATE);
    execute(db, "ROLLBACK");
    CHECK(statement_rows(s) == 1 && statement_rows(t) == 1);
    execute(db, "DROP FUNCTION label");
    CHECK(statement_rows(s) == 1);
    CHECK(db_execute(t) == DB_STATE);
    db_finalize(s);
    db_finalize(t);
    /* Views too: a statement compiled from a replaced view is stale. */
    execute(db, "CREATE VIEW small AS SELECT id FROM t WHERE id < 4");
    s = prepare(db, "SELECT * FROM (SELECT id FROM small) q");
    CHECK(statement_rows(s) == 3);
    execute(db, "CREATE OR REPLACE VIEW small AS SELECT id FROM t WHERE id < 3");
    CHECK(db_execute(s) == DB_STATE);
    db_finalize(s);
    CHECK(row_count(db, "SELECT * FROM small") == 2);
    expect_error(db, "SELECT tag(1)", DB_SYNTAX);
    execute(db, "CREATE FUNCTION label(k INT) RETURNS VARCHAR(10) RETURN 'L' || CAST(k AS TEXT)");
    scalar(db, "SELECT tag(5) = 'L5/6'", DB_BOOLEAN, 1);
    /* Allocation failures while creating, replacing and calling functions. */
    failures = sweep(db, &fault, "CREATE FUNCTION f2(a INT, b TEXT) RETURNS TEXT RETURN b || CAST(add(a, 1) AS TEXT)", 1);
    failures += sweep(db, &fault, "CREATE OR REPLACE FUNCTION add(a INT, b INT) RETURNS INT RETURN b + a", 1);
    failures += sweep(db, &fault, "DROP FUNCTION tag", 1);
    failures += sweep(db, &fault, "SELECT id, tag(v), add(id, v) FROM t WHERE id < 9 AND add(v, 1) > 2 "
                                  "ORDER BY tag(id)", 0);
    failures += sweep(db, &fault, "SELECT * FROM information_schema.routines, information_schema.parameters", 0);
    scalar(db, "SELECT CAST(SUM(add(id, v)) AS INT) FROM t", DB_INTEGER, 20100 + 400);
    /* Defaults and named arguments; table functions with SQL/PSM bodies,
     * whose routines run as their rows are read. */
    execute(db, "CREATE FUNCTION greet(k INT, word TEXT DEFAULT 'hi') RETURNS TEXT RETURN word || CAST(k AS TEXT)");
    execute(db, "CREATE FUNCTION upto(n INT, step INT DEFAULT 1) RETURNS TABLE (k INT, w TEXT) READS SQL DATA BEGIN "
                "DECLARE i INT DEFAULT 1; WHILE i <= n DO SET k = i; SET w = greet(i); RETURN NEXT; "
                "SET i = i + step; END WHILE; RETURN QUERY SELECT id, w FROM t WHERE id > 198; END");
    execute(db, "CREATE FUNCTION evens(n int) RETURNS SETOF int LANGUAGE plpgsql AS $$ BEGIN FOR i IN 1..n LOOP "
                "IF i % 2 = 0 THEN RETURN NEXT i; END IF; END LOOP; RETURN QUERY EXECUTE 'SELECT $1 * 100' "
                "USING n; END $$");
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM upto(5, step => 2)", DB_INTEGER, 5);
    failures += sweep(db, &fault, "SELECT greet(1), greet(word => 'yo', k => 2), u.w FROM upto(3) AS u", 0);
    failures += sweep(db, &fault, "SELECT t.id, e.evens FROM t, LATERAL evens(t.v) AS e WHERE t.id < 6", 0);
    failures += sweep(db, &fault, "SELECT evens(4)", 0);
    scalar(db, "SELECT CAST(SUM(evens) AS INT) FROM evens(4)", DB_INTEGER, 406);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    /* Functions survive the log, a checkpoint and reopening. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE k(id INT PRIMARY KEY, n TEXT)");
    execute(db, "INSERT INTO k VALUES (1, 'one'), (2, 'two')");
    execute(db, "CREATE FUNCTION name_of(i INT) RETURNS TEXT DETERMINISTIC RETURN (SELECT n FROM k WHERE id = i)");
    execute(db, "CREATE FUNCTION shout(i INT) RETURNS TEXT RETURN UPPER(name_of(i)) || '!'");
    execute(db, "BEGIN");
    execute(db, "CREATE OR REPLACE FUNCTION shout(i INT) RETURNS TEXT RETURN 'no'");
    execute(db, "ROLLBACK");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT shout(2) = 'TWO!'", DB_BOOLEAN, 1);
    execute(db, "CREATE OR REPLACE FUNCTION shout(i INT) RETURNS TEXT RETURN LOWER(name_of(i)) || '?'");
    execute(db, "CHECKPOINT");
    execute(db, "DROP FUNCTION name_of");
    execute(db, "CREATE FUNCTION name_of(i INT) RETURNS TEXT RETURN 'n' || CAST(i AS TEXT)");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    scalar(db, "SELECT shout(7) = 'n7?'", DB_BOOLEAN, 1);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.routines", DB_INTEGER, 2);
    scalar(db, "SELECT is_deterministic = 'NO' FROM information_schema.routines WHERE routine_name = 'name_of'",
           DB_BOOLEAN, 1);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("SQL-invoked function allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_triggers(void)
{
    char dir[] = "dsadb-test-trigger-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const char *sql;
    size_t failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, v INT, w TEXT)");
    execute(db, "CREATE TABLE log(what TEXT, id INT, v INT)");
    execute(db, "CREATE TABLE totals(k INT PRIMARY KEY, n INT)");
    execute(db, "INSERT INTO totals VALUES (1, 0)");
    execute(db, "CREATE TRIGGER t_before BEFORE INSERT OR UPDATE ON t FOR EACH ROW "
                "BEGIN ATOMIC SET new.w = UPPER(COALESCE(new.w, 'none')); SET new.v = COALESCE(new.v, 0); END");
    execute(db, "CREATE TRIGGER t_after AFTER UPDATE OF v ON t REFERENCING OLD ROW AS o NEW ROW AS n "
                "FOR EACH ROW WHEN (o.v <> n.v) INSERT INTO log VALUES ('update', n.id, n.v - o.v)");
    execute(db, "CREATE TRIGGER t_stmt AFTER INSERT ON t REFERENCING NEW TABLE AS added FOR EACH STATEMENT "
                "UPDATE totals SET n = n + (SELECT COUNT(*) FROM added) WHERE k = 1");
    /* Parameters of the triggering statement reach the rows triggers see. */
    s = prepare(db, "INSERT INTO t VALUES (?, ?, ?)");
    CHECK(db_bind_integer(s, 1, 1) == DB_OK && db_bind_null(s, 2) == DB_OK && db_bind_text(s, 3, "a", 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_reset(s);
    CHECK(db_bind_integer(s, 1, 2) == DB_OK && db_bind_integer(s, 2, 5) == DB_OK && db_bind_null(s, 3) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_reset(s);
    /* A trigger created after the statement was prepared still fires. */
    execute(db, "CREATE TRIGGER t_late AFTER INSERT ON t FOR EACH ROW INSERT INTO log VALUES ('late', new.id, new.v)");
    CHECK(db_bind_integer(s, 1, 3) == DB_OK && db_bind_integer(s, 2, 7) == DB_OK && db_bind_text(s, 3, "c", 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE w IN ('A', 'NONE', 'C') AND v IN (0, 5, 7)", DB_INTEGER, 3);
    scalar(db, "SELECT n FROM totals", DB_INTEGER, 3);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM log WHERE what = 'late'", DB_INTEGER, 1);
    execute(db, "UPDATE t SET v = v + 10 WHERE id < 3");
    scalar(db, "SELECT CAST(SUM(v) AS INT) FROM log WHERE what = 'update'", DB_INTEGER, 20);
    /* Allocation failures while creating, firing and dropping triggers. */
    sql = "CREATE TRIGGER t_more AFTER DELETE ON t REFERENCING OLD TABLE AS gone "
          "FOR EACH STATEMENT INSERT INTO log SELECT 'gone', id, v FROM gone";
    failures = sweep(db, &fault, sql, 1);
    execute(db, sql);
    failures += sweep(db, &fault, "INSERT INTO t VALUES (10, 1, 'x'), (11, NULL, NULL)", 1);
    failures += sweep(db, &fault, "UPDATE t SET v = v * 2, w = w || '!' WHERE id <= 3", 1);
    failures += sweep(db, &fault, "INSERT INTO t VALUES (20, 2, 'y')", 0);
    failures += sweep(db, &fault, "DELETE FROM t WHERE id = 20", 0);
    failures += sweep(db, &fault, "DROP TRIGGER t_after", 1);
    failures += sweep(db, &fault, "DROP TABLE t", 1);
    failures += sweep(db, &fault, "ALTER TABLE t RENAME TO u", 1);
    failures += sweep(db, &fault, "SELECT * FROM information_schema.triggers", 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t", DB_INTEGER, 3);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM log WHERE what = 'gone' AND id = 20", DB_INTEGER, 1);
    /* PL/pgSQL trigger functions, their procedures kept from statement to
     * statement: a failure leaves them, and the memory, as they were. */
    execute(db, "CREATE TABLE pl(id INT PRIMARY KEY, v INT, w TEXT)");
    execute(db, "CREATE FUNCTION pl_before() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                "IF NEW.v < 0 THEN RETURN NULL; END IF; NEW.w := coalesce(NEW.w, '') || TG_OP; RETURN NEW; END $$");
    execute(db, "CREATE FUNCTION pl_after() RETURNS trigger LANGUAGE plpgsql AS $$ DECLARE n int; BEGIN "
                "SELECT count(*) INTO n FROM changed; INSERT INTO log VALUES (TG_ARGV[0], n, TG_NARGS); "
                "RETURN NULL; END $$");
    execute(db, "CREATE TRIGGER pl_b BEFORE INSERT OR UPDATE ON pl FOR EACH ROW EXECUTE FUNCTION pl_before()");
    execute(db, "CREATE TRIGGER pl_a AFTER INSERT OR UPDATE ON pl REFERENCING NEW TABLE AS changed "
                "FOR EACH STATEMENT EXECUTE FUNCTION pl_after('pl')");
    sweep_may_shrink = 1;
    failures += sweep(db, &fault, "INSERT INTO pl VALUES (1, 1, 'a'), (2, -1, 'b'), (3, 3, NULL)", 1);
    execute(db, "INSERT INTO pl VALUES (1, 1, 'a'), (2, -1, 'b'), (3, 3, NULL)");
    failures += sweep(db, &fault, "UPDATE pl SET v = v + 1, w = w || '!'", 1);
    failures += sweep(db, &fault, "INSERT INTO pl VALUES (4, 4, 'd')", 0);
    sweep_may_shrink = 0;
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM pl", DB_INTEGER, 3);
    scalar(db, "SELECT CAST(SUM(id) AS INT) FROM log WHERE what = 'pl'", DB_INTEGER, 3);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM pl WHERE w = 'aINSERT' OR w = 'INSERT' OR w = 'dINSERT'",
           DB_INTEGER, 3);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    /* Triggers survive the log, a checkpoint and reopening; what they did is
     * logged with the statement and replayed, not fired again. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY, v INT)");
    execute(db, "CREATE TABLE audit(id INT, v INT)");
    execute(db, "CREATE TRIGGER p_audit AFTER INSERT OR UPDATE ON p FOR EACH ROW INSERT INTO audit VALUES (new.id, new.v)");
    execute(db, "INSERT INTO p VALUES (1, 10), (2, 20)");
    execute(db, "BEGIN");
    execute(db, "UPDATE p SET v = v + 1");
    execute(db, "ROLLBACK");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM audit", DB_INTEGER, 2);
    execute(db, "ALTER TABLE p RENAME TO q");
    execute(db, "CHECKPOINT");
    execute(db, "UPDATE q SET v = 0 WHERE id = 1");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM audit", DB_INTEGER, 3);
    execute(db, "INSERT INTO q VALUES (3, 30)");
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM audit", DB_INTEGER, 4);
    execute(db, "DROP TABLE q");
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.triggers", DB_INTEGER, 0);
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.triggers", DB_INTEGER, 0);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("trigger allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_updatable_views(void)
{
    char dir[] = "dsadb-test-view-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s, *t;
    const db_batch_t *b;
    size_t failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, v INT, w TEXT DEFAULT 'd')");
    execute(db, "INSERT INTO t SELECT x, x % 7, 'w' || CAST(x AS TEXT) FROM generate_series(1, 40) AS g(x)");
    execute(db, "CREATE VIEW low AS SELECT id, v, w FROM t WHERE v < 5");
    execute(db, "CREATE VIEW lower_checked (k, val, doubled) AS SELECT id, v, v * 2 FROM low AS l "
                "WHERE l.v > 0 WITH CASCADED CHECK OPTION");
    /* Parameters bind through the view's columns. */
    s = prepare(db, "INSERT INTO lower_checked (k, val) VALUES (?, ?)");
    CHECK(db_bind_integer(s, 1, 100) == DB_OK && db_bind_integer(s, 2, 3) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_reset(s);
    CHECK(db_bind_integer(s, 1, 101) == DB_OK && db_bind_integer(s, 2, 6) == DB_OK);
    CHECK(db_execute(s) == DB_CONSTRAINT);
    CHECK(!strcmp(db_last_error(db)->message, "new row violates WITH CHECK OPTION of view low"));
    db_reset(s);
    t = prepare(db, "UPDATE lower_checked SET val = val + ? WHERE doubled = ? RETURNING k, doubled");
    CHECK(db_bind_integer(t, 1, 1) == DB_OK && db_bind_integer(t, 2, 6) == DB_OK);
    CHECK(db_execute(t) == DB_OK && db_next(t, &b) == DB_ROW && b->row_count == 7);
    CHECK(b->columns[1].integers[0] == 8);
    db_reset(t);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE v = 4", DB_INTEGER, 13);
    /* Replacing a view below invalidates statements written through it. */
    execute(db, "BEGIN");
    execute(db, "CREATE OR REPLACE VIEW low AS SELECT id, v, w FROM t WHERE v < 6");
    CHECK(db_execute(s) == DB_STATE && db_execute(t) == DB_STATE);
    execute(db, "ROLLBACK");
    CHECK(db_bind_integer(s, 1, 102) == DB_OK && db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
    db_finalize(t);
    s = prepare(db, "DELETE FROM low WHERE id = 102");
    execute(db, "DROP VIEW lower_checked");
    CHECK(db_execute(s) == DB_OK);
    execute(db, "DROP VIEW low");
    CHECK(db_execute(s) == DB_STATE);
    db_finalize(s);
    execute(db, "CREATE VIEW low AS SELECT id, v, w FROM t WHERE v < 5");
    execute(db, "CREATE VIEW lower_checked (k, val, doubled) AS SELECT id, v, v * 2 FROM low AS l "
                "WHERE l.v > 0 WITH LOCAL CHECK OPTION");
    /* Allocation failures while creating views and writing through them. */
    failures = sweep(db, &fault, "CREATE VIEW mid AS SELECT k AS id, val FROM lower_checked "
                                 "WHERE val < 4 WITH CHECK OPTION", 1);
    execute(db, "CREATE VIEW mid AS SELECT k AS id, val FROM lower_checked WHERE val < 4 WITH CHECK OPTION");
    failures += sweep(db, &fault, "INSERT INTO mid VALUES (200, 1), (201, 2) RETURNING *", 1);
    failures += sweep(db, &fault, "UPDATE mid SET val = val + 1 WHERE id IN (SELECT k FROM lower_checked "
                                  "WHERE doubled = 2) RETURNING id, val", 1);
    failures += sweep(db, &fault, "DELETE FROM mid WHERE val = 3", 1);
    failures += sweep(db, &fault, "INSERT INTO lower_checked (k, val) SELECT id + 300, v FROM t WHERE v = 2", 0);
    failures += sweep(db, &fault, "SELECT * FROM information_schema.views, information_schema.tables", 0);
    /* CASCADED checks the conditions below it, innermost first. */
    expect_error(db, "INSERT INTO mid VALUES (202, 7)", DB_CONSTRAINT);
    CHECK(!strcmp(db_last_error(db)->message, "new row violates WITH CHECK OPTION of view low"));
    expect_error(db, "INSERT INTO mid VALUES (202, 4)", DB_CONSTRAINT);
    CHECK(!strcmp(db_last_error(db)->message, "new row violates WITH CHECK OPTION of view mid"));
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE id > 300", DB_INTEGER, 6);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    /* Check options survive the log, a checkpoint, reopening and snapshots. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY, v INT)");
    execute(db, "CREATE VIEW pos AS SELECT id, v FROM p WHERE v > 0 WITH LOCAL CHECK OPTION");
    execute(db, "CREATE VIEW small AS SELECT * FROM pos WHERE v < 10 WITH CASCADED CHECK OPTION");
    execute(db, "INSERT INTO small VALUES (1, 5)");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    expect_error(db, "INSERT INTO small VALUES (2, -5)", DB_CONSTRAINT);
    CHECK(!strcmp(db_last_error(db)->message, "new row violates WITH CHECK OPTION of view pos"));
    execute(db, "CHECKPOINT");
    execute(db, "UPDATE small SET v = v + 1");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    expect_error(db, "UPDATE small SET v = 10", DB_CONSTRAINT);
    scalar(db, "SELECT v FROM p WHERE id = 1", DB_INTEGER, 6);
    scalar(db, "SELECT check_option = 'LOCAL' FROM information_schema.views WHERE table_name = 'pos'",
           DB_BOOLEAN, 1);
    sprintf(path, "%s.snap", dir);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    close_db(db);
    CHECK(db_open_snapshot(&config, path, &db) == DB_OK);
    diagnostic_db = db;
    expect_error(db, "INSERT INTO small VALUES (3, 30)", DB_CONSTRAINT);
    execute(db, "INSERT INTO small VALUES (3, 3)");
    scalar(db, "SELECT check_option = 'CASCADED' FROM information_schema.views WHERE table_name = 'small'",
           DB_BOOLEAN, 1);
    CHECK(db_close(db) == DB_OK);
    CHECK(remove(path) == 0);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("updatable view allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_instead_triggers(void)
{
    char dir[] = "dsadb-test-instead-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s, *t;
    size_t failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, v INT, w TEXT)");
    execute(db, "CREATE TABLE log(what TEXT, n INT)");
    execute(db, "INSERT INTO t SELECT x, x % 4, 'w' || CAST(x AS TEXT) FROM generate_series(1, 30) AS g(x)");
    execute(db, "CREATE VIEW groups AS SELECT v, COUNT(*) AS n, MAX(w) AS top FROM t GROUP BY v");
    execute(db, "CREATE VIEW plain AS SELECT id, v FROM t");
    /* Statements prepared before a trigger appears or goes must be prepared again. */
    s = prepare(db, "INSERT INTO plain VALUES (?, ?)");
    CHECK(db_bind_integer(s, 1, 100) == DB_OK && db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_reset(s);
    CHECK(db_prepare(db, "DELETE FROM groups WHERE n > ?", &t) == DB_CONSTRAINT && !t);
    execute(db, "CREATE TRIGGER plain_ins INSTEAD OF INSERT ON plain FOR EACH ROW "
                "INSERT INTO log VALUES ('plain', new.id)");
    CHECK(db_bind_integer(s, 1, 101) == DB_OK && db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_execute(s) == DB_STATE);
    db_finalize(s);
    s = prepare(db, "INSERT INTO plain VALUES (?, ?)");
    CHECK(db_bind_integer(s, 1, 101) == DB_OK && db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_changes(s) == 1);
    db_reset(s);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE id = 101", DB_INTEGER, 0);
    scalar(db, "SELECT n FROM log WHERE what = 'plain'", DB_INTEGER, 101);
    execute(db, "BEGIN");
    execute(db, "DROP TRIGGER plain_ins");
    CHECK(db_execute(s) == DB_STATE);
    execute(db, "ROLLBACK");
    CHECK(db_bind_integer(s, 1, 102) == DB_OK && db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
    execute(db, "CREATE TRIGGER groups_del INSTEAD OF DELETE ON groups FOR EACH ROW "
                "BEGIN ATOMIC DELETE FROM t WHERE v = old.v; INSERT INTO log VALUES (old.top, old.n); END");
    execute(db, "CREATE TRIGGER groups_upd INSTEAD OF UPDATE ON groups FOR EACH ROW "
                "UPDATE t SET w = new.top WHERE v = old.v AND w = old.top");
    /* Each view row the triggers replaced a change for counts as changed. */
    s = prepare(db, "UPDATE groups SET top = top WHERE v > ?");
    CHECK(db_bind_integer(s, 1, 0) == DB_OK && db_execute(s) == DB_OK && db_changes(s) == 3);
    db_finalize(s);
    /* Allocation failures while creating triggers and changing views through them. */
    failures = sweep(db, &fault, "CREATE TRIGGER groups_ins INSTEAD OF INSERT ON groups FOR EACH ROW "
                                 "INSERT INTO t VALUES (new.n, new.v, new.top)", 1);
    execute(db, "CREATE TRIGGER groups_ins INSTEAD OF INSERT ON groups FOR EACH ROW "
                "INSERT INTO t VALUES (new.n, new.v, new.top)");
    failures += sweep(db, &fault, "INSERT INTO groups VALUES (7, 200, 'a'), (8, 201, 'b') RETURNING *", 1);
    failures += sweep(db, &fault, "INSERT INTO groups (n, v) SELECT id + 300, v FROM t WHERE id < 3", 1);
    failures += sweep(db, &fault, "UPDATE groups SET top = top || '!' WHERE v < 2 RETURNING v, top", 1);
    failures += sweep(db, &fault, "DELETE FROM groups WHERE v = 3", 0);
    failures += sweep(db, &fault, "SELECT * FROM information_schema.views, information_schema.triggers", 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE v = 3", DB_INTEGER, 0);
    scalar(db, "SELECT n FROM log WHERE what = 'w7'", DB_INTEGER, 7);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    /* INSTEAD OF triggers survive the log, a checkpoint and snapshots. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY, v INT)");
    execute(db, "CREATE VIEW sums AS SELECT SUM(v) AS total FROM p");
    execute(db, "CREATE TRIGGER sums_ins INSTEAD OF INSERT ON sums FOR EACH ROW "
                "INSERT INTO p VALUES ((SELECT COALESCE(MAX(id), 0) + 1 FROM p), new.total)");
    execute(db, "INSERT INTO sums VALUES (5)");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "INSERT INTO sums VALUES (6)");
    execute(db, "CHECKPOINT");
    execute(db, "ALTER TABLE sums RENAME TO totals");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    execute(db, "INSERT INTO totals VALUES (7)");
    scalar(db, "SELECT CAST(total AS INT) FROM totals", DB_INTEGER, 18);
    sprintf(path, "%s.snap", dir);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    close_db(db);
    CHECK(db_open_snapshot(&config, path, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "INSERT INTO totals VALUES (8)");
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM p", DB_INTEGER, 4);
    execute(db, "DROP VIEW totals");
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.triggers", DB_INTEGER, 0);
    CHECK(db_close(db) == DB_OK);
    CHECK(remove(path) == 0);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("INSTEAD OF trigger allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_domains(void)
{
    char dir[] = "dsadb-test-domain-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    size_t failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE DOMAIN pos AS INTEGER DEFAULT 1 NOT NULL CHECK (VALUE > 0)");
    execute(db, "CREATE DOMAIN label AS VARCHAR(8) DEFAULT 'none' CHECK (VALUE <> '') CHECK (VALUE <> 'x')");
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, a pos, b label, c INT)");
    execute(db, "INSERT INTO t (id, c) SELECT x, x FROM generate_series(1, 40) AS g(x)");
    /* A prepared write depends on its columns' domains. */
    s = prepare(db, "INSERT INTO t (id) VALUES (?)");
    CHECK(db_bind_integer(s, 1, 100) == DB_OK && db_execute(s) == DB_OK);
    db_reset(s);
    execute(db, "ALTER DOMAIN pos SET DEFAULT 2");
    CHECK(db_bind_integer(s, 1, 101) == DB_OK && db_execute(s) == DB_STATE);
    db_finalize(s);
    execute(db, "INSERT INTO t (id) VALUES (101)");
    scalar(db, "SELECT a FROM t WHERE id = 100", DB_INTEGER, 1);
    scalar(db, "SELECT a FROM t WHERE id = 101", DB_INTEGER, 2);
    expect_error(db, "INSERT INTO t (id, a) VALUES (102, 0)", DB_CONSTRAINT);
    expect_error(db, "UPDATE t SET b = 'x' WHERE id = 1", DB_CONSTRAINT);
    expect_error(db, "SELECT CAST(c - 5 AS pos) FROM t", DB_CONSTRAINT);
    expect_error(db, "DROP DOMAIN pos", DB_CONSTRAINT);
    /* Allocation failures in every domain statement. */
    failures = sweep(db, &fault, "CREATE DOMAIN small AS SMALLINT DEFAULT 5 CHECK (VALUE BETWEEN 0 AND 10) "
                                 "CONSTRAINT not7 CHECK (VALUE <> 7)", 1);
    execute(db, "CREATE DOMAIN small AS SMALLINT DEFAULT 5 CHECK (VALUE BETWEEN 0 AND 10) "
                "CONSTRAINT not7 CHECK (VALUE <> 7)");
    failures += sweep(db, &fault, "CREATE TABLE u(id INT PRIMARY KEY, s small, l label DEFAULT 'own')", 1);
    execute(db, "CREATE TABLE u(id INT PRIMARY KEY, s small, l label DEFAULT 'own')");
    failures += sweep(db, &fault, "INSERT INTO u (id) SELECT id FROM t", 1);
    failures += sweep(db, &fault, "INSERT INTO u (id, s, l) SELECT id, c % 7, b || 'y' FROM t", 1);
    failures += sweep(db, &fault, "UPDATE t SET b = b || 'z' WHERE id < 10", 1);
    failures += sweep(db, &fault, "ALTER DOMAIN label SET DEFAULT 'some'", 1);
    failures += sweep(db, &fault, "ALTER DOMAIN pos ADD CONSTRAINT under CHECK (VALUE < 1000)", 1);
    failures += sweep(db, &fault, "ALTER DOMAIN pos DROP CONSTRAINT pos_check", 1);
    failures += sweep(db, &fault, "ALTER DOMAIN pos DROP NOT NULL", 1);
    failures += sweep(db, &fault, "ALTER TABLE t ADD COLUMN d small", 1);
    failures += sweep(db, &fault, "ALTER TABLE t ADD COLUMN e label", 1);
    failures += sweep(db, &fault, "ALTER TABLE u ALTER COLUMN l DROP DEFAULT", 1);
    failures += sweep(db, &fault, "ALTER TABLE u ALTER COLUMN l SET DEFAULT 'set'", 1);
    failures += sweep(db, &fault, "ALTER TABLE t ALTER COLUMN a SET DEFAULT 3", 1);
    failures += sweep(db, &fault, "SELECT CAST(c AS pos), CAST(b AS label) FROM t WHERE c IS NOT NULL", 0);
    failures += sweep(db, &fault, "SELECT * FROM information_schema.domains, information_schema.domain_constraints", 0);
    failures += sweep(db, &fault, "SELECT column_name, domain_name FROM information_schema.columns", 0);
    execute(db, "CREATE FUNCTION dec(x pos) RETURNS pos RETURN x - 1");
    failures += sweep(db, &fault, "SELECT dec(c + 1) FROM t WHERE c IS NOT NULL", 0);
    execute(db, "CREATE DOMAIN spare AS TEXT CHECK (VALUE LIKE 'a%')");
    failures += sweep(db, &fault, "DROP DOMAIN spare", 1);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE a = 1", DB_INTEGER, 41);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    /* Domains, their columns and inherited defaults survive the log, a
     * checkpoint and snapshots; a domain change after reopening reaches
     * the columns. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE DOMAIN pos AS INTEGER DEFAULT 1 CHECK (VALUE > 0)");
    execute(db, "CREATE DOMAIN tag AS VARCHAR(4) DEFAULT 'none'");
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, a pos, b tag)");
    execute(db, "INSERT INTO t (id) VALUES (1)");
    execute(db, "BEGIN");
    execute(db, "ALTER DOMAIN pos SET DEFAULT 5");
    execute(db, "ALTER TABLE t ADD COLUMN c pos");
    execute(db, "ALTER DOMAIN pos SET DEFAULT 6");
    execute(db, "COMMIT");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    CHECK(db_integrity_check(db) == DB_OK);
    scalar(db, "SELECT c FROM t WHERE id = 1", DB_INTEGER, 5);
    execute(db, "INSERT INTO t (id) VALUES (2)");
    scalar(db, "SELECT a + c FROM t WHERE id = 2", DB_INTEGER, 12);
    expect_error(db, "INSERT INTO t (id, c) VALUES (3, -1)", DB_CONSTRAINT);
    execute(db, "CHECKPOINT");
    execute(db, "ALTER DOMAIN pos SET DEFAULT 7");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "INSERT INTO t (id) VALUES (3)");
    scalar(db, "SELECT a FROM t WHERE id = 3", DB_INTEGER, 7);
    sprintf(path, "%s.snap", dir);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    close_db(db);
    CHECK(db_open_snapshot(&config, path, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "INSERT INTO t (id) VALUES (4)");
    scalar(db, "SELECT c FROM t WHERE id = 4", DB_INTEGER, 7);
    expect_error(db, "INSERT INTO t (id, a) VALUES (5, 0)", DB_CONSTRAINT);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.domains", DB_INTEGER, 2);
    CHECK(db_close(db) == DB_OK);
    CHECK(remove(path) == 0);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    /* A domain's checks keep no text from one value to the next. */
    db_config_init(&config);
    config.memory_limit = 2 * 1024 * 1024;
    db = open_db(&config);
    execute(db, "CREATE DOMAIN up AS TEXT CHECK (UPPER(VALUE) = VALUE) CHECK (LOWER(VALUE) <> VALUE)");
    CHECK(row_count(db, "SELECT CAST(UPPER('w' || CAST(x AS TEXT)) AS up) FROM generate_series(1, 200000) AS g(x)")
          == 200000);
    close_db(db);
    printf("domain allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_assertions(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    size_t failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, v INT)");
    execute(db, "CREATE TABLE u(id INT PRIMARY KEY, w INT)");
    execute(db, "INSERT INTO t SELECT x, x FROM generate_series(1, 30) AS g(x)");
    execute(db, "INSERT INTO u SELECT x, x * 2 FROM generate_series(1, 30) AS g(x)");
    failures = sweep(db, &fault, "CREATE ASSERTION pos CHECK (NOT EXISTS (SELECT 1 FROM t WHERE v < 0))", 1);
    execute(db, "CREATE ASSERTION pos CHECK (NOT EXISTS (SELECT 1 FROM t WHERE v < 0))");
    execute(db, "CREATE ASSERTION sums CHECK ((SELECT SUM(v) FROM t) <= (SELECT SUM(w) FROM u)) "
                "DEFERRABLE INITIALLY DEFERRED");
    expect_error(db, "INSERT INTO t VALUES (100, -1)", DB_CONSTRAINT);
    expect_error(db, "UPDATE t SET v = v + 1000 WHERE id = 1", DB_CONSTRAINT);
    /* Prepared statements check assertions created after them. */
    s = prepare(db, "UPDATE t SET v = ? WHERE id = 2");
    CHECK(db_bind_integer(s, 1, -5) == DB_OK && db_execute(s) == DB_CONSTRAINT);
    db_reset(s);
    CHECK(db_bind_integer(s, 1, 3) == DB_OK && db_execute(s) == DB_OK);
    db_finalize(s);
    s = prepare(db, "INSERT INTO t VALUES (100, 1), (101, -1)");
    CHECK(db_execute(s) == DB_CONSTRAINT && db_changes(s) == 0);
    db_finalize(s);
    failures += sweep(db, &fault, "INSERT INTO t VALUES (100, 1)", 0);
    execute(db, "DELETE FROM t WHERE id = 100");
    failures += sweep(db, &fault, "UPDATE t SET v = v + 1 WHERE id < 5", 1);
    failures += sweep(db, &fault, "DELETE FROM u WHERE id > 25", 0);
    execute(db, "INSERT INTO u SELECT x, x * 2 FROM generate_series(26, 30) AS g(x)");
    failures += sweep(db, &fault, "SELECT * FROM information_schema.assertions, information_schema.check_constraints", 0);
    failures += sweep(db, &fault, "DROP ASSERTION sums", 1);
    execute(db, "BEGIN");
    execute(db, "INSERT INTO t VALUES (200, 10000)");
    expect_error(db, "COMMIT", DB_CONSTRAINT);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t", DB_INTEGER, 30);
    expect_error(db, "DROP TABLE u", DB_CONSTRAINT);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    db = open_db(&config);
    execute(db, "CREATE TABLE n(id INT PRIMARY KEY, t TEXT)");
    execute(db, "INSERT INTO n SELECT x, 'A' || CHR(778) || CHR(54620) || CHR(64257) FROM generate_series(1, 20) AS g(x)");
    failures += sweep(db, &fault, "SELECT NORMALIZE(t), NORMALIZE(t, NFKD), t IS NFC NORMALIZED FROM n", 0);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("assertion and normalization allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_delta_tables(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    const char *sql;
    db_memory_stats_t before, after;
    size_t failures;
    long id;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, v INT, w TEXT)");
    execute(db, "CREATE TABLE seen(id INT)");
    execute(db, "CREATE TRIGGER tr AFTER INSERT ON t FOR EACH ROW INSERT INTO seen VALUES (new.id)");
    execute(db, "INSERT INTO t SELECT x, x, 'w' || CAST(x AS TEXT) FROM generate_series(1, 40) AS g(x)");
    /* Allocation failures while changing, checking FINAL TABLE, querying
     * and keeping the result: a failed statement leaves nothing behind.
     * Outside a transaction too, once the journal has grown. */
    execute(db, "BEGIN");
    execute(db, "INSERT INTO t SELECT id + 100, v, w FROM t WHERE id <= 20");
    execute(db, "ROLLBACK");
    failures = sweep(db, &fault, "SELECT COUNT(*), MAX(x.w) FROM FINAL TABLE (INSERT INTO t SELECT id + 100, v, w "
                                 "FROM t WHERE id <= 20) AS x", 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t", DB_INTEGER, 60);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM seen", DB_INTEGER, 60);
    failures += sweep(db, &fault, "SELECT * FROM OLD TABLE (UPDATE t SET w = w || '!' WHERE id > 100) AS x "
                                  "ORDER BY id", 1);
    failures += sweep(db, &fault, "SELECT x.id FROM OLD TABLE (DELETE FROM t WHERE id > 100) AS x", 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t", DB_INTEGER, 40);
    sql = "SELECT * FROM NEW TABLE (MERGE INTO t USING (SELECT x AS k FROM generate_series(35, 45) AS g(x)) AS s "
          "ON t.id = s.k WHEN MATCHED THEN UPDATE SET v = -v WHEN NOT MATCHED THEN INSERT VALUES (s.k, s.k, 'm')) AS x";
    execute(db, "BEGIN");
    execute(db, sql);
    execute(db, "ROLLBACK");
    failures += sweep(db, &fault, sql, 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE v < 0", DB_INTEGER, 6);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t", DB_INTEGER, 45);
    /* The query and the change are one statement. */
    expect_error(db, "SELECT 1 / 0 FROM FINAL TABLE (INSERT INTO t VALUES (500, 1, 'x')) AS x", DB_RANGE);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE id = 500", DB_INTEGER, 0);
    execute(db, "CREATE TRIGGER fix AFTER INSERT ON t FOR EACH ROW WHEN (new.w = 'fix') "
                "UPDATE t SET v = 0 WHERE id = new.id");
    expect_error(db, "SELECT * FROM FINAL TABLE (INSERT INTO t VALUES (501, 1, 'fix')) AS x", DB_STATE);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM seen WHERE id = 501", DB_INTEGER, 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM NEW TABLE (INSERT INTO t VALUES (501, 1, 'fix')) AS x",
           DB_INTEGER, 1);
    scalar(db, "SELECT v FROM t WHERE id = 501", DB_INTEGER, 0);
    /* Each execution changes again; the rows stay readable after reset. */
    s = prepare(db, "SELECT x.id FROM FINAL TABLE (INSERT INTO t VALUES (?, ?, 'p')) AS x");
    for (id = 600; id < 603; id++) {
        CHECK(db_bind_integer(s, 1, id) == DB_OK && db_bind_integer(s, 2, id) == DB_OK);
        CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 1);
        CHECK(b->columns[0].integers[0] == id && db_next(s, &b) == DB_DONE);
        db_reset(s);
    }
    CHECK(db_bind_integer(s, 1, 600) == DB_OK && db_execute(s) == DB_CONSTRAINT);
    db_finalize(s);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t WHERE w = 'p'", DB_INTEGER, 3);
    expect_error(db, "SELECT * FROM (SELECT * FROM FINAL TABLE (INSERT INTO t VALUES (700, 1, 'x')) AS x) AS y",
                 DB_SYNTAX);
    /* A failure at the implicit commit releases the kept rows at once. */
    execute(db, "CREATE TABLE few(id INT PRIMARY KEY)");
    execute(db, "CREATE ASSERTION small CHECK ((SELECT COUNT(*) FROM few) < 4) DEFERRABLE INITIALLY DEFERRED");
    s = prepare(db, "SELECT * FROM FINAL TABLE (INSERT INTO few SELECT x FROM generate_series(?, ?) AS g(x)) AS x");
    CHECK(db_bind_integer(s, 1, 1) == DB_OK && db_bind_integer(s, 2, 2) == DB_OK && db_execute(s) == DB_OK);
    db_reset(s);
    CHECK(db_bind_integer(s, 1, 3) == DB_OK && db_bind_integer(s, 2, 9) == DB_OK && db_execute(s) == DB_CONSTRAINT);
    db_memory_stats(db, &before);
    CHECK(db_execute(s) == DB_CONSTRAINT);
    db_memory_stats(db, &after);
    CHECK(after.used == before.used && db_next(s, &b) == DB_STATE);
    db_finalize(s);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM few", DB_INTEGER, 2);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("delta table allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_primary_keys(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    size_t failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    failures = sweep(db, &fault, "CREATE TABLE k(a INT, b TEXT, v INT, CONSTRAINT kk PRIMARY KEY (b, a))", 1);
    execute(db, "CREATE TABLE k(a INT, b TEXT, v INT, CONSTRAINT kk PRIMARY KEY (b, a))");
    execute(db, "INSERT INTO k SELECT x, 'w' || CAST(x % 7 AS TEXT), x FROM generate_series(1, 50) AS g(x)");
    execute(db, "CREATE TABLE r(a INT, b TEXT, FOREIGN KEY (b, a) REFERENCES k ON UPDATE CASCADE)");
    execute(db, "INSERT INTO r SELECT a, b FROM k WHERE a < 10");
    failures += sweep(db, &fault, "INSERT INTO k SELECT x, 'w' || CAST(x % 7 AS TEXT), 0 FROM generate_series(40, 60) "
                                  "AS g(x) ON CONFLICT (a, b) DO UPDATE SET v = k.v + excluded.a", 1);
    failures += sweep(db, &fault, "UPDATE k SET a = a + 100 WHERE a < 5", 1);
    expect_error(db, "INSERT INTO k VALUES (1, 'w1', 0)", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO k VALUES (NULL, 'w1', 0)", DB_CONSTRAINT);
    expect_error(db, "ALTER TABLE k DROP CONSTRAINT kk", DB_CONSTRAINT);
    execute(db, "DROP TABLE r");
    failures += sweep(db, &fault, "ALTER TABLE k DROP CONSTRAINT kk", 1);
    execute(db, "ALTER TABLE k DROP CONSTRAINT kk");
    failures += sweep(db, &fault, "ALTER TABLE k ADD PRIMARY KEY (a, v)", 1);
    execute(db, "ALTER TABLE k ADD PRIMARY KEY (a, v)");
    expect_error(db, "ALTER TABLE k ADD PRIMARY KEY (b)", DB_CONSTRAINT);
    /* Errors point at the PRIMARY KEY clause. */
    expect_error(db, "ALTER TABLE k ADD PRIMARY KEY (b, b)", DB_CONSTRAINT);
    CHECK(db_last_error(db)->offset == 18);
    expect_error(db, "CREATE TABLE e(a TEXT, b TEXT, PRIMARY KEY (b, a, b))", DB_CONSTRAINT);
    CHECK(db_last_error(db)->offset == 31);
    expect_error(db, "CREATE TABLE e(a TEXT, b TEXT, UNIQUE (a), c TEXT CONSTRAINT k PRIMARY KEY, CONSTRAINT k CHECK (a > b))",
                 DB_CONSTRAINT);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.table_constraints "
               "WHERE table_name = 'k' AND constraint_type = 'PRIMARY KEY'", DB_INTEGER, 1);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("primary key allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_periods(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    size_t failures;
    const char *sql;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    sql = "CREATE TABLE b(room INT, s DATE, f DATE, v INT, PERIOD FOR p (s, f), PRIMARY KEY (room, p WITHOUT OVERLAPS))";
    failures = sweep(db, &fault, sql, 1);
    execute(db, sql);
    execute(db, "INSERT INTO b SELECT x % 10, DATE '2020-01-01' + x, DATE '2020-01-01' + x + 1, x "
                "FROM generate_series(1, 60) AS g(x)");
    sql = "INSERT INTO b SELECT x, DATE '2021-01-01' + x, DATE '2021-01-01' + x + 3, 0 FROM generate_series(1, 20) AS g(x)";
    execute(db, "BEGIN");
    execute(db, sql);
    execute(db, "ROLLBACK");
    failures += sweep(db, &fault, sql, 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM b", DB_INTEGER, 80);
    failures += sweep(db, &fault, "UPDATE b SET s = s - 1 WHERE v > 0 AND v < 10", 1);
    expect_error(db, "UPDATE b SET s = s - 10 WHERE v = 15", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO b VALUES (1, DATE '2020-01-02', DATE '2020-01-02', 0)", DB_CONSTRAINT);
    failures += sweep(db, &fault, "SELECT COUNT(*) FROM b AS x, b AS y WHERE x.p OVERLAPS y.p AND x.room < y.room "
                                  "AND PERIOD (x.s, x.f + 1) CONTAINS DATE '2020-02-01'", 0);
    execute(db, "CREATE TABLE l(k INT, s DATE, f DATE, PERIOD FOR q (s, f))");
    execute(db, "INSERT INTO l SELECT x % 5, DATE '2020-01-01' + x, DATE '2020-01-02' + x FROM generate_series(1, 40) AS g(x)");
    failures += sweep(db, &fault, "ALTER TABLE l ADD CONSTRAINT lk UNIQUE (k, q WITHOUT OVERLAPS)", 1);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.periods", DB_INTEGER, 2);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("period allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_portions(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    size_t failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE b(room INT, guest TEXT, s DATE, f DATE, n INT GENERATED ALWAYS AS (f - s), "
                "PERIOD FOR p (s, f), PRIMARY KEY (room, p WITHOUT OVERLAPS), CHECK (n > 0))");
    execute(db, "CREATE TABLE log(what TEXT, room INT)");
    execute(db, "CREATE TRIGGER bi BEFORE INSERT ON b FOR EACH ROW SET NEW.guest = NEW.guest || '+'");
    execute(db, "CREATE TRIGGER ai AFTER INSERT ON b FOR EACH ROW INSERT INTO log VALUES ('ai', NEW.room)");
    execute(db, "INSERT INTO b (room, guest, s, f) SELECT x, 'g' || CAST(x AS TEXT), DATE '2020-01-01', "
                "DATE '2020-03-01' FROM generate_series(1, 30) AS g(x)");
    failures = sweep(db, &fault, "UPDATE b FOR PORTION OF p FROM DATE '2020-01-10' TO DATE '2020-01-20' "
                                 "SET guest = 'new' WHERE room < 4", 1);
    failures += sweep(db, &fault, "DELETE FROM b FOR PORTION OF p FROM DATE '2020-02-01' TO DATE '2020-02-02' "
                                  "WHERE room > 27 RETURNING room, s, f", 1);
    failures += sweep(db, &fault, "SELECT COUNT(*) FROM OLD TABLE (UPDATE b FOR PORTION OF p FROM DATE '2020-01-05' "
                                  "TO DATE '2020-01-06' SET guest = 'x' WHERE room = 7) AS o", 1);
    failures += sweep(db, &fault, "UPDATE b AS x SET guest = x.guest || '!' WHERE x.room = 3", 1);
    /* Autocommit: a failure undoes the change and its leftovers. */
    failures += sweep(db, &fault, "UPDATE b FOR PORTION OF p FROM DATE '2020-01-15' TO DATE '2020-01-16' "
                                  "SET guest = 'y' WHERE room = 5", 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM b WHERE room = 5", DB_INTEGER, 3);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM b", DB_INTEGER, 32);
    expect_error(db, "UPDATE b FOR PORTION OF p FROM DATE '2020-01-15' TO DATE '2020-01-15' SET guest = 'z'", DB_RANGE);
    expect_error(db, "UPDATE b FOR PORTION OF p FROM DATE '2020-01-01' TO DATE '2020-01-02' SET room = 6 "
                     "WHERE room = 5", DB_CONSTRAINT);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("FOR PORTION OF allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_versioning(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    size_t failures;
    const char *create;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    CHECK(db_set_clock(db, "2024-01-01 00:00:00") == DB_OK);
    create = "CREATE TABLE v(id INT PRIMARY KEY, name TEXT, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING";
    failures = sweep(db, &fault, create, 1);
    execute(db, create);
    execute(db, "INSERT INTO v (id, name) SELECT x, 'n' || CAST(x AS TEXT) FROM generate_series(1, 40) AS g(x)");
    CHECK(db_set_clock(db, "2024-01-02 00:00:00") == DB_OK);
    failures += sweep(db, &fault, "UPDATE v SET name = name || '!' WHERE id < 20", 1);
    failures += sweep(db, &fault, "DELETE FROM v WHERE id > 30", 1);
    failures += sweep(db, &fault, "MERGE INTO v USING (SELECT 3 AS id) AS m ON v.id = m.id "
                                  "WHEN MATCHED THEN UPDATE SET name = 'm'", 1);
    failures += sweep(db, &fault, "INSERT INTO v (id, name) VALUES (4, 'u') ON CONFLICT (id) DO UPDATE SET name = 'u'", 1);
    /* Autocommit: a failure undoes the change and its history. */
    failures += sweep(db, &fault, "UPDATE v SET name = 'x' WHERE id = 5", 0);
    CHECK(db_set_clock(db, "2024-01-03 00:00:00") == DB_OK);
    failures += sweep(db, &fault, "DELETE FROM v WHERE id = 6", 0);
    failures += sweep(db, &fault, "SELECT COUNT(*) FROM v FOR SYSTEM_TIME AS OF TIMESTAMP '2024-01-02 12:00:00'", 0);
    failures += sweep(db, &fault, "SELECT COUNT(*) FROM v FOR SYSTEM_TIME BETWEEN TIMESTAMP '2024-01-01 00:00:00' "
                                  "AND TIMESTAMP '2024-01-02 00:00:00' AS a JOIN v ON a.id = v.id", 0);
    failures += sweep(db, &fault, "ALTER TABLE v RENAME TO w", 1);
    failures += sweep(db, &fault, "DROP TABLE v", 1);
    /* Autocommit: a failure undoes the table with its history. */
    failures += sweep(db, &fault, "CREATE TABLE x(a INT, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
                                  "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) "
                                  "WITH SYSTEM VERSIONING", 0);
    failures += sweep(db, &fault, "ALTER TABLE x RENAME TO y", 0);
    failures += sweep(db, &fault, "DROP TABLE y", 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM v FOR SYSTEM_TIME ALL", DB_INTEGER, 41);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM v FOR SYSTEM_TIME AS OF TIMESTAMP '2024-01-02 12:00:00'",
           DB_INTEGER, 40);
    expect_error(db, "ALTER TABLE v ADD COLUMN x INT", DB_CONSTRAINT);
    expect_error(db, "DELETE FROM \"v$history\"", DB_CONSTRAINT);
    CHECK(db_set_clock(db, "2023-01-01 00:00:00") == DB_OK);
    expect_error(db, "DELETE FROM v", DB_RANGE);
    CHECK(db_set_clock(db, "yesterday") != DB_OK);
    CHECK(db_set_clock(db, NULL) == DB_OK);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("system versioning allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_drop_cascade(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    size_t failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE p(id INT PRIMARY KEY)");
    execute(db, "CREATE TABLE c(pid INT REFERENCES p, n INT)");
    execute(db, "CREATE VIEW v AS SELECT id FROM p");
    execute(db, "CREATE VIEW w AS SELECT id FROM v");
    execute(db, "CREATE TABLE log(a INT)");
    execute(db, "CREATE TRIGGER t1 AFTER INSERT ON log FOR EACH ROW INSERT INTO p VALUES (NEW.a)");
    execute(db, "CREATE ASSERTION few CHECK ((SELECT COUNT(*) FROM p) < 10)");
    failures = sweep(db, &fault, "DROP TABLE p CASCADE", 1);
    failures += sweep(db, &fault, "DROP VIEW v CASCADE", 1);
    expect_error(db, "DROP TABLE p RESTRICT", DB_CONSTRAINT);
    execute(db, "DROP ASSERTION few");
    expect_error(db, "DROP TABLE p RESTRICT", DB_CONSTRAINT);
    /* Autocommit: a failure undoes every drop. */
    failures += sweep(db, &fault, "DROP TABLE p CASCADE", 0);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.tables", DB_INTEGER, 2);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM information_schema.triggers", DB_INTEGER, 0);
    execute(db, "INSERT INTO c VALUES (5, 5)");
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("DROP ... CASCADE allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_match_recognize(void)
{
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    size_t failures;
    const char *sql;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(s TEXT, k INT, p INT)");
    execute(db, "INSERT INTO t SELECT CASE WHEN x % 2 = 0 THEN 'a' ELSE 'b' END, x, (x * 7) % 11 "
                "FROM generate_series(1, 60) AS g(x)");
    /* A prepared query matches the current rows at each execution; the
     * outer statement's parameters filter its output. */
    s = prepare(db, "SELECT COUNT(*), CAST(SUM(n) AS INT) FROM t MATCH_RECOGNIZE (PARTITION BY s ORDER BY k "
                    "MEASURES COUNT(*) AS n, LAST(p) AS last_p PATTERN (strt down+ up+) "
                    "DEFINE down AS p < PREV(p), up AS p > PREV(p)) AS mr WHERE last_p >= ?");
    CHECK(db_bind_integer(s, 1, 0) == DB_OK && db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] > 0);
    db_reset(s);
    execute(db, "DELETE FROM t WHERE s = 'b'");
    CHECK(db_bind_integer(s, 1, 100) == DB_OK && db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].integers[0] == 0);
    db_finalize(s);
    scalar(db, "SELECT CAST(COUNT(*) AS INT) FROM t MATCH_RECOGNIZE (ORDER BY k MEASURES 1 AS one "
               "ALL ROWS PER MATCH PATTERN (x+) DEFINE x AS TRUE) AS mr", DB_INTEGER, 30);
    /* Allocation failures while parsing, matching and producing rows. */
    sql = "SELECT * FROM t MATCH_RECOGNIZE (PARTITION BY s ORDER BY k MEASURES MATCH_NUMBER() AS m, "
          "CLASSIFIER() AS c, FIRST(x.p) AS f, PREV(LAST(p), 1) AS before_last, SUM(y.p) AS total, "
          "AVG(p) AS mean, FINAL COUNT(*) AS n ALL ROWS PER MATCH AFTER MATCH SKIP TO NEXT ROW "
          "PATTERN (PERMUTE(x, y) {- z -}? y*?) SUBSET u = (x, y) "
          "DEFINE x AS p > 3, y AS y.p >= PREV(y.p) OR COUNT(u.*) < 3, z AS z.p = 0) AS mr ORDER BY k";
    failures = sweep(db, &fault, sql, 0);
    failures += sweep(db, &fault, "CREATE VIEW runs AS SELECT * FROM t MATCH_RECOGNIZE (ORDER BY k "
                                  "MEASURES COUNT(*) AS n, FIRST(k) AS k0 PATTERN (up{2,}) "
                                  "DEFINE up AS p > PREV(p)) AS mr", 1);
    execute(db, "CREATE VIEW runs AS SELECT * FROM t MATCH_RECOGNIZE (ORDER BY k MEASURES COUNT(*) AS n, "
                "FIRST(k) AS k0 PATTERN (up{2,}) DEFINE up AS p > PREV(p)) AS mr");
    failures += sweep(db, &fault, "SELECT r.n, t.p FROM runs AS r JOIN t ON t.k = r.k0 ORDER BY r.k0", 0);
    s = prepare(db, sql);
    CHECK(statement_rows(s) > 0 && statement_rows(s) > 0);
    db_finalize(s);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("MATCH_RECOGNIZE allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_sequences(void)
{
    const char *sql[] = {
        "CREATE SEQUENCE s2 AS INTEGER START 10 INCREMENT BY 5 MAXVALUE 100 CYCLE",
        "SELECT NEXT VALUE FOR s, nextval('s'), currval('s') FROM generate_series(1, 3)",
        "INSERT INTO t (v) VALUES ('x'), ('y')",
        "ALTER SEQUENCE s RESTART WITH 50 INCREMENT BY 2",
        "MERGE INTO t USING (SELECT 'm' AS v) AS src ON t.v = src.v WHEN NOT MATCHED THEN INSERT (v) VALUES (src.v)"
    };
    char dir[] = "dsadb-test-sequence-XXXXXX", path[160];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db, *copy;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t i, nth, before, failures, rows;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE SEQUENCE s");
    execute(db, "CREATE TABLE t(id INT GENERATED ALWAYS AS IDENTITY PRIMARY KEY, v TEXT)");
    failures = 0;
    for (i = 0; i < 5; i++) {
        /* Grow the journal and catalog to their working sizes first. */
        execute(db, "BEGIN");
        s = prepare(db, sql[i]);
        CHECK(db_execute(s) == DB_OK);
        while (db_column_count(s) && db_next(s, &b) == DB_ROW) {}
        db_finalize(s);
        execute(db, "ROLLBACK");
        for (nth = 1; nth < 400; nth++) {
            before = fault.bytes;
            execute(db, "BEGIN");
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            if (status == DB_OK && db_column_count(s)) {
                while ((status = db_next(s, &b)) == DB_ROW) {}
                if (status == DB_DONE) status = DB_OK;
            }
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            execute(db, "ROLLBACK");
            CHECK(before == fault.bytes);
            if (status == DB_OK) break;
            failures++;
        }
        CHECK(nth < 400);
    }
    /* NEXTVAL is not undone by ROLLBACK; ALTER SEQUENCE is. */
    scalar(db, "SELECT nextval('s') > 3", DB_BOOLEAN, 1);
    execute(db, "ALTER SEQUENCE s RESTART WITH 7");
    scalar(db, "SELECT CAST(NEXT VALUE FOR s AS INT)", DB_INTEGER, 7);
    scalar(db, "SELECT CAST(currval('s') AS INT)", DB_INTEGER, 7);
    execute(db, "BEGIN");
    execute(db, "ALTER SEQUENCE s RESTART WITH 1 INCREMENT BY 100");
    scalar(db, "SELECT CAST(nextval('s') AS INT)", DB_INTEGER, 1);
    execute(db, "ROLLBACK");
    scalar(db, "SELECT CAST(nextval('s') AS INT)", DB_INTEGER, 8);
    scalar(db, "SELECT CAST(setval('s', 20) AS INT) + CAST(nextval('s') AS INT)", DB_INTEGER, 41);
    scalar(db, "SELECT CAST(setval('s', 30, FALSE) AS INT) + CAST(nextval('s') AS INT)", DB_INTEGER, 60);
    execute(db, "CREATE SEQUENCE c AS SMALLINT START 3 INCREMENT -1 MINVALUE 2 MAXVALUE 3 CYCLE");
    scalar(db, "SELECT SUM(NEXT VALUE FOR c) FROM generate_series(1, 5)", DB_BIGINT, 13);
    execute(db, "CREATE SEQUENCE lim MAXVALUE 2");
    scalar(db, "SELECT CAST(nextval('lim') + nextval('lim') AS INT)", DB_INTEGER, 3);
    expect_error(db, "SELECT nextval('lim')", DB_RANGE);
    expect_error(db, "SELECT currval('c2')", DB_NOT_FOUND);
    execute(db, "CREATE SEQUENCE fresh");
    expect_error(db, "SELECT currval('fresh')", DB_STATE);
    expect_error(db, "CREATE SEQUENCE bad INCREMENT 0", DB_RANGE);
    expect_error(db, "CREATE SEQUENCE bad AS SMALLINT MAXVALUE 40000", DB_RANGE);
    expect_error(db, "CREATE SEQUENCE bad START 5 MAXVALUE 4", DB_RANGE);
    expect_error(db, "CREATE SEQUENCE s", DB_CONSTRAINT);
    execute(db, "CREATE SEQUENCE IF NOT EXISTS s");
    /* PostgreSQL's one-row relation of a sequence: its state. */
    scalar(db, "SELECT CAST(last_value AS INT) FROM s WHERE is_called", DB_INTEGER, 30);
    CHECK(row_count(db, "SELECT * FROM s") == 1);
    expect_error(db, "DELETE FROM s", DB_TYPE);
    expect_error(db, "DROP TABLE s", DB_CONSTRAINT);
    expect_error(db, "DROP SEQUENCE t", DB_CONSTRAINT);
    expect_error(db, "SELECT nextval('t')", DB_TYPE);
    expect_error(db, "CREATE TABLE bad(a INT CHECK (a < nextval('s')))", DB_TYPE);
    CHECK(row_count(db, "SELECT * FROM information_schema.sequences") == 4);
    /* A prepared NEXTVAL needs its sequence. */
    s = prepare(db, "SELECT nextval('fresh')");
    execute(db, "DROP SEQUENCE fresh");
    CHECK(db_execute(s) == DB_STATE);
    db_finalize(s);
    /* Identity columns: ALWAYS takes only DEFAULT unless overridden. */
    execute(db, "DELETE FROM t");
    CHECK(execute(db, "INSERT INTO t (v) VALUES ('a'), ('b')") == 2);
    CHECK(execute(db, "INSERT INTO t VALUES (DEFAULT, 'c')") == 1);
    expect_error(db, "INSERT INTO t VALUES (100, 'd')", DB_CONSTRAINT);
    expect_error(db, "INSERT INTO t SELECT 100, 'd'", DB_CONSTRAINT);
    expect_error(db, "UPDATE t SET id = 5", DB_CONSTRAINT);
    CHECK(execute(db, "INSERT INTO t OVERRIDING SYSTEM VALUE VALUES (100, 'd')") == 1);
    CHECK(execute(db, "INSERT INTO t OVERRIDING USER VALUE VALUES (200, 'e')") == 1);
    scalar(db, "SELECT COUNT(*) FROM t WHERE id = 200", DB_BIGINT, 0);
    CHECK(execute(db, "UPDATE t SET id = DEFAULT WHERE v = 'e'") == 1);
    CHECK(execute(db, "ALTER TABLE t ALTER COLUMN id SET GENERATED BY DEFAULT RESTART WITH 1000") == 0);
    CHECK(execute(db, "INSERT INTO t VALUES (300, 'f')") == 1);
    CHECK(execute(db, "INSERT INTO t (v) VALUES ('g')") == 1);
    scalar(db, "SELECT id FROM t WHERE v = 'g'", DB_INTEGER, 1000);
    execute(db, "BEGIN");
    execute(db, "TRUNCATE t RESTART IDENTITY");
    CHECK(execute(db, "INSERT INTO t (v) VALUES ('h')") == 1);
    scalar(db, "SELECT id FROM t", DB_INTEGER, 1);
    execute(db, "ROLLBACK");
    CHECK(execute(db, "INSERT INTO t (v) VALUES ('i')") == 1);
    scalar(db, "SELECT id FROM t WHERE v = 'i'", DB_INTEGER, 1001);
    execute(db, "BEGIN");
    execute(db, "ALTER TABLE t DROP COLUMN id");
    execute(db, "ROLLBACK");
    scalar(db, "SELECT id FROM t WHERE v = 'i'", DB_INTEGER, 1001);
    expect_error(db, "ALTER TABLE t ALTER COLUMN v RESTART", DB_CONSTRAINT);
    expect_error(db, "CREATE TABLE two(a INT GENERATED ALWAYS AS IDENTITY, b INT GENERATED ALWAYS AS IDENTITY)",
                 DB_CONSTRAINT);
    CHECK(execute(db, "CREATE TABLE g(a INT, b INT GENERATED ALWAYS AS (a * 2) STORED)") == 0);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* Live storage: states survive reopening, checkpoints and snapshots. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE SEQUENCE s START 10");
    execute(db, "CREATE TABLE t(id BIGINT GENERATED BY DEFAULT AS IDENTITY (START WITH 5), v INT)");
    scalar(db, "SELECT CAST(nextval('s') AS INT)", DB_INTEGER, 10);
    CHECK(execute(db, "INSERT INTO t (v) VALUES (1), (2)") == 2);
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT CAST(nextval('s') AS INT)", DB_INTEGER, 11);
    CHECK(execute(db, "INSERT INTO t (v) VALUES (3)") == 1);
    scalar(db, "SELECT CAST(MAX(id) AS INT) FROM t", DB_INTEGER, 7);
    execute(db, "ALTER SEQUENCE s INCREMENT BY 10");
    execute(db, "BEGIN");
    execute(db, "ALTER SEQUENCE s RESTART WITH 500");
    execute(db, "ROLLBACK");
    execute(db, "ALTER TABLE t ALTER COLUMN id SET GENERATED ALWAYS");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT CAST(nextval('s') AS INT)", DB_INTEGER, 21);
    expect_error(db, "INSERT INTO t VALUES (1, 1)", DB_CONSTRAINT);
    execute(db, "CHECKPOINT");
    scalar(db, "SELECT CAST(nextval('s') AS INT)", DB_INTEGER, 31);
    sprintf(path, "%s.snap", dir);
    CHECK(db_save_snapshot(db, path) == DB_OK);
    CHECK(db_open_snapshot(&config, path, &copy) == DB_OK);
    diagnostic_db = copy;
    scalar(copy, "SELECT CAST(nextval('s') AS INT) > 31", DB_BOOLEAN, 1);
    CHECK(execute(copy, "INSERT INTO t (v) VALUES (4)") == 1);
    scalar(copy, "SELECT CAST(MAX(id) AS INT) > 7 FROM t", DB_BOOLEAN, 1);
    expect_error(copy, "INSERT INTO t VALUES (1, 1)", DB_CONSTRAINT);
    CHECK(db_close(copy) == DB_OK);
    CHECK(remove(path) == 0);
    diagnostic_db = db;
    execute(db, "DROP SEQUENCE s");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    expect_error(db, "SELECT nextval('s')", DB_NOT_FOUND);
    rows = row_count(db, "SELECT * FROM t");
    CHECK(rows == 3);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("sequence allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_lateral(void)
{
    const char *sql[] = {
        "SELECT c.name, t.amount FROM c, LATERAL (SELECT o.amount FROM o WHERE o.cid = c.id "
        "ORDER BY o.amount DESC LIMIT 2) AS t",
        "SELECT c.name, s.total FROM c LEFT JOIN LATERAL (SELECT SUM(o.amount) AS total FROM o "
        "WHERE o.cid = c.id AND o.amount > 4) AS s ON s.total IS NOT NULL ORDER BY c.name",
        "SELECT c.id, g.value, x.label FROM c CROSS JOIN LATERAL (SELECT value FROM generate_series(1, c.id)) AS g "
        "JOIN LATERAL (SELECT c.name || CAST(g.value AS TEXT) AS label) AS x ON TRUE"
    };
    size_t expected[3];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t i, nth, before, failures, rows;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    config.batch_rows = 2;
    db = open_db(&config);
    execute(db, "CREATE TABLE c(id INT PRIMARY KEY, name TEXT)");
    execute(db, "CREATE TABLE o(id INT PRIMARY KEY, cid INT, amount INT)");
    execute(db, "INSERT INTO c VALUES (1, 'ann'), (2, 'bob'), (3, 'cy')");
    execute(db, "INSERT INTO o VALUES (10, 1, 5), (11, 1, 50), (12, 1, 20), (13, 2, 7), (14, 2, 3)");
    for (i = 0; i < 3; i++) expected[i] = row_count(db, sql[i]);
    CHECK(expected[0] == 4 && expected[1] == 3 && expected[2] == 6);
    failures = 0;
    for (i = 0; i < 3; i++) {
        for (nth = 1; nth < 2000; nth++) {
            before = fault.bytes;
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            rows = 0;
            if (status == DB_OK) {
                while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
            }
            fault.fail_at = 0;
            CHECK(status == DB_NOMEM || (status == DB_DONE && rows == expected[i]));
            db_finalize(s);
            CHECK(before == fault.bytes);
            if (status == DB_DONE && fault.calls < nth) break;
            failures++;
        }
        CHECK(nth < 2000);
    }
    scalar(db, "SELECT SUM(t.amount) FROM c, LATERAL (SELECT o.amount FROM o WHERE o.cid = c.id "
               "ORDER BY o.amount DESC LIMIT 2) AS t", DB_BIGINT, 80);
    scalar(db, "SELECT COUNT(*) FROM c LEFT JOIN LATERAL (SELECT o.id FROM o WHERE o.cid = c.id) AS t ON TRUE "
               "WHERE t.id IS NULL", DB_BIGINT, 1);
    /* Parameters, re-execution and an early stop restart every prefix. */
    s = prepare(db, "SELECT c.id, t.amount FROM c, LATERAL (SELECT o.amount FROM o WHERE o.cid = c.id "
                    "AND o.amount > ?) AS t ORDER BY c.id LIMIT ?");
    CHECK(db_parameter_count(s) == 2);
    CHECK(db_bind_integer(s, 1, 4) == DB_OK && db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 1 && b->columns[0].integers[0] == 1);
    db_reset(s);
    CHECK(db_bind_integer(s, 1, 6) == DB_OK && db_bind_integer(s, 2, 10) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    rows = 0;
    while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
    CHECK(status == DB_DONE && rows == 3);
    db_finalize(s);
    scalar(db, "SELECT SUM((SELECT t.v FROM (SELECT 1 AS k) AS one, LATERAL (SELECT c.id * one.k AS v) AS t)) "
               "FROM c", DB_BIGINT, 6);
    expect_error(db, "SELECT * FROM c, LATERAL (SELECT * FROM o WHERE o.cid = later.id) AS t, c AS later",
                 DB_NOT_FOUND);
    expect_error(db, "SELECT * FROM c RIGHT JOIN LATERAL (SELECT 1 AS one) AS t ON TRUE", DB_SYNTAX);
    expect_error(db, "SELECT * FROM c, LATERAL o", DB_SYNTAX);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);
    printf("LATERAL allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_ordered_aggregates(void)
{
    const char *sql[] = {
        "SELECT g, LISTAGG(s, ',') WITHIN GROUP (ORDER BY x DESC), PERCENTILE_CONT(0.5) WITHIN GROUP "
        "(ORDER BY x), MODE() WITHIN GROUP (ORDER BY s) FROM p GROUP BY g",
        "SELECT LISTAGG(DISTINCT s, '|'), PERCENTILE_DISC(0.75) WITHIN GROUP (ORDER BY s), MEDIAN(x) FROM p",
        "SELECT g, STRING_AGG(s, '; ' ORDER BY s DESC) FILTER (WHERE x > 1) FROM p GROUP BY g ORDER BY 2 LIMIT 2"
    };
    size_t expected[3];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    size_t i, pass, nth, before, failures, rows;
    failures = 0;
    for (pass = 0; pass < 2; pass++) {
        memset(&fault, 0, sizeof(fault));
        db_config_init(&config);
        config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
        config.batch_rows = 2;
        db = open_db(&config);
        db_set_sort_memory(db, pass);
        execute(db, "CREATE TABLE p(id INT PRIMARY KEY, g INT, x INT, s TEXT)");
        execute(db, "INSERT INTO p VALUES (1, 1, 3, 'c'), (2, 1, 1, 'a'), (3, 1, 2, NULL), (4, 2, 5, 'e'), "
                    "(5, 2, 5, 'e'), (6, 2, 4, 'dd'), (7, 3, NULL, NULL)");
        for (i = 0; i < 3; i++) expected[i] = row_count(db, sql[i]);
        CHECK(expected[0] == 3 && expected[1] == 1 && expected[2] == 2);
        for (i = 0; i < 3; i++) {
            for (nth = 1; nth < 2000; nth++) {
                before = fault.bytes;
                fault.calls = 0; fault.fail_at = nth;
                s = NULL;
                status = db_prepare(db, sql[i], &s);
                if (status == DB_OK) status = db_execute(s);
                rows = 0;
                if (status == DB_OK) {
                    while ((status = db_next(s, &b)) == DB_ROW) rows += b->row_count;
                }
                fault.fail_at = 0;
                CHECK(status == DB_NOMEM || (status == DB_DONE && rows == expected[i]));
                db_finalize(s);
                CHECK(before == fault.bytes);
                if (status == DB_DONE && fault.calls < nth) break;
                failures++;
            }
            CHECK(nth < 2000);
        }
        scalar(db, "SELECT LISTAGG(s, ',') WITHIN GROUP (ORDER BY x DESC) = 'e,e,dd,c,a' FROM p", DB_BOOLEAN, 1);
        scalar(db, "SELECT LISTAGG(s) WITHIN GROUP (ORDER BY s NULLS FIRST) = 'acddee' FROM p", DB_BOOLEAN, 1);
        scalar(db, "SELECT LISTAGG(DISTINCT s, ',' ON OVERFLOW TRUNCATE '...' WITHOUT COUNT) = 'a,c,dd,e' FROM p",
               DB_BOOLEAN, 1);
        scalar(db, "SELECT STRING_AGG(s, '-' ORDER BY id DESC) = 'dd-e-e-a-c' FROM p", DB_BOOLEAN, 1);
        scalar(db, "SELECT LISTAGG(s, ',') FROM p WHERE g = 3", DB_NULL, 0);
        scalar(db, "SELECT COUNT(*) FROM (SELECT g, LISTAGG(s, ',') AS l FROM p GROUP BY g) AS t "
                   "WHERE l IS NULL", DB_BIGINT, 1);
        scalar(db, "SELECT PERCENTILE_CONT(0.25) WITHIN GROUP (ORDER BY x DESC) = 4.75e0 FROM p", DB_BOOLEAN, 1);
        scalar(db, "SELECT PERCENTILE_CONT(0.5) WITHIN GROUP (ORDER BY x) = 3.5e0 FROM p", DB_BOOLEAN, 1);
        scalar(db, "SELECT PERCENTILE_DISC(0) WITHIN GROUP (ORDER BY x) FROM p", DB_INTEGER, 1);
        scalar(db, "SELECT PERCENTILE_DISC(0.5) WITHIN GROUP (ORDER BY x) FROM p", DB_INTEGER, 3);
        scalar(db, "SELECT PERCENTILE_DISC(1) WITHIN GROUP (ORDER BY x) FROM p", DB_INTEGER, 5);
        scalar(db, "SELECT MODE() WITHIN GROUP (ORDER BY x) FROM p", DB_INTEGER, 5);
        scalar(db, "SELECT MODE() WITHIN GROUP (ORDER BY x DESC) FROM p WHERE g = 1", DB_INTEGER, 3);
        scalar(db, "SELECT MEDIAN(x) = 3.5e0 FROM p", DB_BOOLEAN, 1);
        s = prepare(db, "SELECT g FROM p GROUP BY g HAVING PERCENTILE_DISC(?) WITHIN GROUP (ORDER BY x) > 2 ORDER BY g");
        CHECK(db_bind_decimal(s, 1, "0.5") == DB_OK);
        CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 1 &&
              b->columns[0].integers[0] == 2);
        db_finalize(s);
        expect_error(db, "SELECT PERCENTILE_CONT(1.5) WITHIN GROUP (ORDER BY x) FROM p", DB_RANGE);
        expect_error(db, "SELECT PERCENTILE_CONT('a') WITHIN GROUP (ORDER BY x) FROM p", DB_TYPE);
        expect_error(db, "SELECT PERCENTILE_CONT(0.5) WITHIN GROUP (ORDER BY s) FROM p", DB_TYPE);
        expect_error(db, "SELECT PERCENTILE_CONT(x) WITHIN GROUP (ORDER BY x) FROM p", DB_TYPE);
        expect_error(db, "SELECT PERCENTILE_CONT(0.5) FROM p", DB_SYNTAX);
        expect_error(db, "SELECT PERCENTILE_CONT(0.5) WITHIN GROUP (ORDER BY x, id) FROM p", DB_SYNTAX);
        expect_error(db, "SELECT LISTAGG(x, ',') FROM p", DB_TYPE);
        expect_error(db, "SELECT LISTAGG(s, 1) FROM p", DB_TYPE);
        expect_error(db, "SELECT LISTAGG(DISTINCT s, ',') WITHIN GROUP (ORDER BY x) FROM p", DB_SYNTAX);
        /* LISTAGG is a window function, as PostgreSQL's STRING_AGG; with an
         * order of its own, or as a percentile, it is not. */
        scalar(db, "SELECT COUNT(DISTINCT l) FROM (SELECT LISTAGG(s, ',') OVER () AS l FROM p) AS t", DB_BIGINT, 1);
        expect_error(db, "SELECT LISTAGG(s, ',') WITHIN GROUP (ORDER BY s) OVER () FROM p", DB_SYNTAX);
        expect_error(db, "SELECT PERCENTILE_CONT(0.5) WITHIN GROUP (ORDER BY x) OVER () FROM p", DB_SYNTAX);
        expect_error(db, "SELECT STRING_AGG(s) FROM p", DB_SYNTAX);
        expect_error(db, "SELECT STRING_AGG(s, ',' ORDER BY s) WITHIN GROUP (ORDER BY s) FROM p", DB_SYNTAX);
        close_db(db);
        CHECK(!fault.blocks && !fault.bytes);
    }
    printf("ordered aggregate allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_binary_set_functions(void)
{
    db_t *db;
    size_t pass;
    for (pass = 0; pass < 2; pass++) {
        db = open_db(NULL);
        db_set_sort_memory(db, pass);
        execute(db, "CREATE TABLE p(g INT, x INT, y DOUBLE PRECISION, d DECIMAL(6,2))");
        execute(db, "INSERT INTO p VALUES (1, 1, 2, 2), (1, 2, 4.5, 4.5), (1, 3, 5.5, 5.5), (1, NULL, 9, 9), "
                    "(2, 5, 1, 1), (2, 6, NULL, NULL), (3, 7, 7, 7), (3, 7, 8, 8)");
        /* Group 1: Sxx = 2, Syy = 6.5, Sxy = 3.5 over three complete pairs. */
        scalar(db, "SELECT ABS(COVAR_POP(y, x) - 3.5e0 / 3) < 1e-12 FROM p WHERE g = 1", DB_BOOLEAN, 1);
        scalar(db, "SELECT COVAR_SAMP(y, x) = 1.75e0 AND REGR_SLOPE(y, x) = 1.75e0 AND "
                   "REGR_INTERCEPT(y, x) = 0.5e0 FROM p WHERE g = 1", DB_BOOLEAN, 1);
        scalar(db, "SELECT ABS(CORR(d, x) - 3.5e0 / SQRT(13e0)) < 1e-12 FROM p WHERE g = 1", DB_BOOLEAN, 1);
        scalar(db, "SELECT ABS(REGR_R2(y, x) - 12.25e0 / 13) < 1e-12 FROM p WHERE g = 1", DB_BOOLEAN, 1);
        scalar(db, "SELECT REGR_AVGX(y, x) = 2e0 AND REGR_AVGY(y, x) = 4e0 AND REGR_SXX(y, x) = 2e0 AND "
                   "REGR_SYY(y, x) = 6.5e0 AND REGR_SXY(y, x) = 3.5e0 FROM p WHERE g = 1", DB_BOOLEAN, 1);
        scalar(db, "SELECT REGR_COUNT(y, x) FROM p", DB_BIGINT, 6);
        scalar(db, "SELECT REGR_COUNT(y, x) FROM p WHERE FALSE", DB_BIGINT, 0);
        scalar(db, "SELECT CORR(y, x) FROM p WHERE FALSE", DB_NULL, 0);
        /* One pair, or no spread in X, leaves the ratios undefined. */
        scalar(db, "SELECT COVAR_SAMP(y, x) FROM p WHERE g = 2", DB_NULL, 0);
        scalar(db, "SELECT REGR_SLOPE(y, x) FROM p WHERE g = 3", DB_NULL, 0);
        scalar(db, "SELECT COVAR_POP(y, x) = 0e0 FROM p WHERE g = 3", DB_BOOLEAN, 1);
        CHECK(row_count(db, "SELECT g, CORR(y, x), REGR_COUNT(y, x) FILTER (WHERE g > 1) FROM p GROUP BY g") == 3);
        scalar(db, "SELECT COUNT(*) FROM (SELECT REGR_SLOPE(y, x) OVER (ORDER BY x ROWS BETWEEN 1 PRECEDING "
                   "AND CURRENT ROW) AS s FROM p) AS w WHERE s IS NOT NULL", DB_BIGINT, 3);
        expect_error(db, "SELECT CORR(DISTINCT y, x) FROM p", DB_SYNTAX);
        expect_error(db, "SELECT CORR(y) FROM p", DB_SYNTAX);
        expect_error(db, "SELECT CORR(y, 'a') FROM p", DB_TYPE);
        expect_error(db, "SELECT SUM(x) FROM p GROUP BY CORR(y, x)", DB_TYPE);
        close_db(db);
    }
}

/* Composite types through the public API: a record's fields one by one
 * (db_record_next) and its text (db_record_pg_text); and statements that
 * build, read and cast records, each allocation of them failed in turn,
 * leave nothing behind. */
static void test_composite_types(void)
{
    static const char *const statements[] = {
        "INSERT INTO ct VALUES (3, ROW(ROW(5, 'q r'), 2.50, NULL))",
        "UPDATE ct SET c = '(\"(6,\"\"x\"\")\",1,{a})' WHERE id = 1",
        "SELECT ((c).p).b, (c).* FROM ct ORDER BY c",
        "SELECT CAST(c AS TEXT), to_jsonb(c) FROM ct WHERE c IS NOT NULL",
        "SELECT ROW(1, 'x')::pair = (1, 'x')::pair, '(7,y)'::pair",
        "SELECT c, count(*) FROM ct GROUP BY c"
    };
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_text_t text;
    char buffer[DB_ELEMENT_BUFFER], written[80];
    size_t offset, n, k, nth, before;
    long integer;
    int type, valid;
    db_status_t status;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TYPE pair AS (a integer, b text)");
    execute(db, "CREATE TYPE combo AS (p pair, n numeric(5,2), tags text[])");
    execute(db, "CREATE TABLE ct (id integer PRIMARY KEY, c combo)");
    execute(db, "INSERT INTO ct VALUES (1, ROW(ROW(1, 'a,b'), 1.5, ARRAY['x'])), (2, NULL)");
    s = prepare(db, "SELECT c, (c).p FROM ct WHERE id = 1");
    CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
    CHECK(b->columns[0].type == DB_RECORD && b->columns[1].type == DB_RECORD);
    CHECK(db_record_size(&b->columns[0].texts[0]) == 3);
    offset = 0;
    CHECK(db_record_next(&b->columns[0].texts[0], &offset, &type, &valid, &integer, &text, buffer));
    CHECK(type == DB_RECORD && valid && db_record_size(&text) == 2);
    CHECK(db_record_next(&b->columns[0].texts[0], &offset, &type, &valid, &integer, &text, buffer));
    CHECK(type == DB_DECIMAL && valid && text.size == 4 && !memcmp(text.data, "1.50", 4));
    CHECK(db_record_next(&b->columns[0].texts[0], &offset, &type, &valid, &integer, &text, buffer));
    CHECK(type == DB_ARRAY + DB_TEXT && valid);
    CHECK(!db_record_next(&b->columns[0].texts[0], &offset, &type, &valid, &integer, &text, buffer));
    offset = 0;
    CHECK(db_record_next(&b->columns[1].texts[0], &offset, &type, &valid, &integer, &text, buffer));
    CHECK(type == DB_INTEGER && valid && integer == 1);
    n = db_record_pg_text(&b->columns[0].texts[0], written, sizeof(written));
    CHECK(n == 24 && !memcmp(written, "(\"(1,\"\"a,b\"\")\",1.50,{x})", n));
    /* Cut to the room given, the length whole. */
    CHECK(db_record_pg_text(&b->columns[0].texts[0], written, 3) == 24 && !memcmp(written, "(\"(", 3));
    db_finalize(s);
    scalar(db, "SELECT ((c).p).a FROM ct WHERE id = 1", DB_INTEGER, 1);
    expect_error(db, "SELECT '(1,2,3)'::pair", DB_TYPE);
    CHECK(!strcmp(db_last_error(db)->sqlstate, "22P02"));
    CHECK(db_last_error_field(db, 'D') && !strcmp(db_last_error_field(db, 'D'), "Too many columns."));
    expect_error(db, "DROP TYPE pair", DB_CONSTRAINT);
    CHECK(!strcmp(db_last_error(db)->sqlstate, "2BP01"));
    CHECK(db_last_error_field(db, 'D') &&
          !strcmp(db_last_error_field(db, 'D'), "column p of composite type combo depends on type pair"));
    for (k = 0; k < sizeof(statements) / sizeof(statements[0]); k++) {
        for (nth = 1; nth < 2000; nth++) {
            before = fault.bytes;
            execute(db, "BEGIN");
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, statements[k], &s);
            if (status == DB_OK) status = db_execute(s);
            while (status == DB_OK && (status = db_next(s, &b)) == DB_ROW) status = DB_OK;
            if (status == DB_DONE) status = DB_OK;
            fault.fail_at = 0;
            db_finalize(s);
            if (status != DB_OK && status != DB_NOMEM) fprintf(stderr, "composite: %s\n", statements[k]);
            CHECK(status == DB_NOMEM || status == DB_OK);
            execute(db, "ROLLBACK");
            CHECK(before == fault.bytes);
            if (status == DB_OK) break;
        }
        CHECK(nth < 2000);
    }
    scalar(db, "SELECT count(*) FROM ct", DB_BIGINT, 2);
    close_db(db);
}

static void test_replace_view(void)
{
    char dir[] = "dsadb-test-replace-XXXXXX", path[128];
    const char *sql = "CREATE OR REPLACE VIEW v (n, label) AS SELECT a * 10, b FROM t WHERE a > 1";
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(a INT, b TEXT)");
    execute(db, "INSERT INTO t VALUES (1, 'x'), (2, 'y')");
    execute(db, "CREATE OR REPLACE VIEW v AS SELECT a FROM t");
    execute(db, "BEGIN");
    execute(db, sql);
    execute(db, "ROLLBACK");
    failures = 0;
    for (nth = 1; nth < 300; nth++) {
        before = fault.bytes;
        execute(db, "BEGIN");
        fault.calls = 0; fault.fail_at = nth;
        s = NULL;
        status = db_prepare(db, sql, &s);
        if (status == DB_OK) status = db_execute(s);
        fault.fail_at = 0;
        db_finalize(s);
        CHECK(status == DB_NOMEM || status == DB_OK);
        if (status != DB_OK) scalar(db, "SELECT SUM(a) FROM v", DB_BIGINT, 3);
        execute(db, "ROLLBACK");
        CHECK(before == fault.bytes);
        if (status == DB_OK) break;
        failures++;
    }
    CHECK(nth < 300);
    execute(db, sql);
    scalar(db, "SELECT SUM(n) FROM v", DB_BIGINT, 20);
    execute(db, "CREATE VIEW w AS SELECT n FROM v");
    expect_error(db, "CREATE OR REPLACE VIEW v AS SELECT * FROM v", DB_CONSTRAINT);
    expect_error(db, "CREATE OR REPLACE VIEW v AS SELECT n FROM w", DB_CONSTRAINT);
    expect_error(db, "CREATE OR REPLACE VIEW t AS SELECT 1", DB_CONSTRAINT);
    expect_error(db, "CREATE OR REPLACE VIEW IF NOT EXISTS v AS SELECT 1", DB_SYNTAX);
    expect_error(db, "CREATE OR REPLACE TABLE v (a INT)", DB_SYNTAX);
    execute(db, "CREATE OR REPLACE VIEW v AS SELECT a + 100 AS n FROM t");
    scalar(db, "SELECT SUM(n) FROM w", DB_BIGINT, 203);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* Replacement survives WAL replay and checkpoints. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE t(a INT)");
    execute(db, "INSERT INTO t VALUES (1), (2)");
    execute(db, "CREATE VIEW v AS SELECT a FROM t");
    execute(db, "CREATE OR REPLACE VIEW v AS SELECT a * 2 AS d FROM t");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT SUM(d) FROM v", DB_BIGINT, 6);
    execute(db, "CHECKPOINT");
    execute(db, "CREATE OR REPLACE VIEW v AS SELECT a * 3 AS e FROM t");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT SUM(e) FROM v", DB_BIGINT, 9);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("view replacement allocation failures checked: %lu\n", (unsigned long)failures);
}

static void test_merge(void)
{
    const char *sql[] = {
        "MERGE INTO t USING s ON t.id = s.id WHEN MATCHED AND s.n < 0 THEN DELETE "
        "WHEN MATCHED THEN UPDATE SET n = t.n + s.n, tag = s.tag "
        "WHEN NOT MATCHED THEN INSERT (n, tag) VALUES (s.n, s.tag)",
        "MERGE INTO t AS x USING (SELECT id, n FROM s WHERE n > 0 AND id IS NOT NULL) AS v ON x.id = v.id "
        "WHEN NOT MATCHED THEN INSERT VALUES (v.id + 10, v.n, 'v', CURRENT_DATE)"
    };
    char dir[] = "dsadb-test-merge-XXXXXX", path[128];
    db_config_t config;
    fault_allocator_t fault;
    db_t *db;
    db_stmt_t *s;
    db_status_t status;
    size_t i, nth, before, failures;
    memset(&fault, 0, sizeof(fault));
    db_config_init(&config);
    config.allocate = fault_allocate; config.release = fault_release; config.allocator_user = &fault;
    db = open_db(&config);
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, n INT CHECK (n < 100), tag TEXT UNIQUE, "
                "added DATE DEFAULT CURRENT_DATE)");
    execute(db, "INSERT INTO t (id, n, tag) VALUES (1, 10, 'a'), (2, 20, 'b'), (3, 30, 'c')");
    execute(db, "CREATE TABLE s(id INT, n INT, tag TEXT)");
    execute(db, "INSERT INTO s VALUES (2, 5, 'bb'), (3, -1, NULL), (4, 40, 'd'), (NULL, 1, 'e')");
    execute(db, "BEGIN");
    execute(db, sql[0]);
    execute(db, sql[1]);
    execute(db, "ROLLBACK");
    failures = 0;
    for (i = 0; i < 2; i++) {
        for (nth = 1; nth < 400; nth++) {
            before = fault.bytes;
            execute(db, "BEGIN");
            fault.calls = 0; fault.fail_at = nth;
            s = NULL;
            status = db_prepare(db, sql[i], &s);
            if (status == DB_OK) status = db_execute(s);
            fault.fail_at = 0;
            db_finalize(s);
            CHECK(status == DB_NOMEM || status == DB_OK);
            execute(db, "ROLLBACK");
            CHECK(before == fault.bytes);
            if (status == DB_OK) break;
            failures++;
        }
        CHECK(nth < 400);
    }
    /* Update 2, delete 3, insert 4 and the unmatched NULL key with
     * generated keys. The sweep's rolled-back key 14 is not reused. */
    CHECK(execute(db, sql[0]) == 4);
    CHECK(row_count(db, "SELECT * FROM t") == 4);
    scalar(db, "SELECT n FROM t WHERE id = 2", DB_INTEGER, 25);
    scalar(db, "SELECT COUNT(*) FROM t WHERE id = 3", DB_BIGINT, 0);
    scalar(db, "SELECT id FROM t WHERE tag = 'd'", DB_INTEGER, 15);
    scalar(db, "SELECT id FROM t WHERE tag = 'e'", DB_INTEGER, 16);
    scalar(db, "SELECT COUNT(*) FROM t WHERE added = CURRENT_DATE", DB_BIGINT, 4);
    /* Errors leave the table unchanged. */
    expect_error(db, "MERGE INTO t USING s ON t.n > 0 WHEN MATCHED THEN UPDATE SET n = 1", DB_CONSTRAINT);
    CHECK(strstr(db_last_error(db)->message, "twice") != NULL);
    CHECK(execute(db, "MERGE INTO t USING s ON t.n > 0 WHEN MATCHED THEN DO NOTHING") == 0);
    expect_error(db, "MERGE INTO t USING s ON t.id = s.id WHEN MATCHED THEN UPDATE SET n = 500", DB_CONSTRAINT);
    expect_error(db, "MERGE INTO t USING s ON t.id = s.id WHEN NOT MATCHED THEN INSERT (id, tag) "
                     "VALUES (s.id, 'a')", DB_CONSTRAINT);
    expect_error(db, "MERGE INTO t USING s ON FALSE WHEN NOT MATCHED THEN INSERT (id) VALUES (1)",
                 DB_CONSTRAINT);
    scalar(db, "SELECT SUM(n) FROM t", DB_BIGINT, 76);
    /* A deleted key and tag can be inserted again by the same statement. */
    CHECK(execute(db, "MERGE INTO t USING (SELECT 1 AS id, 1 AS k UNION ALL SELECT 60, 1) AS k "
                      "ON t.id = k.id WHEN MATCHED THEN DELETE "
                      "WHEN NOT MATCHED THEN INSERT VALUES (k.k, 11, 'a', NULL)") == 2);
    scalar(db, "SELECT SUM(n) FROM t", DB_BIGINT, 77);
    scalar(db, "SELECT COUNT(*) FROM t WHERE id = 1 AND added IS NULL", DB_BIGINT, 1);
    /* Parameters follow text order: USING, ON, then the WHEN clauses. */
    CHECK(db_prepare(db, "MERGE INTO t USING (SELECT CAST(? AS INT) AS id) AS k ON t.id = k.id + ? "
                         "WHEN MATCHED AND t.n > ? THEN UPDATE SET n = ? "
                         "WHEN NOT MATCHED THEN INSERT (id, n) VALUES (k.id, ?)", &s) == DB_OK);
    CHECK(db_parameter_count(s) == 5);
    CHECK(db_bind_integer(s, 1, 1) == DB_OK);
    CHECK(db_bind_integer(s, 2, 1) == DB_OK);
    CHECK(db_bind_integer(s, 3, 0) == DB_OK);
    CHECK(db_bind_integer(s, 4, 77) == DB_OK);
    CHECK(db_bind_integer(s, 5, 0) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_changes(s) == 1);
    scalar(db, "SELECT n FROM t WHERE id = 2", DB_INTEGER, 77);
    CHECK(db_bind_integer(s, 1, 50) == DB_OK);
    CHECK(db_bind_integer(s, 5, 9) == DB_OK);
    CHECK(db_execute(s) == DB_OK && db_changes(s) == 1);
    scalar(db, "SELECT n FROM t WHERE id = 50", DB_INTEGER, 9);
    execute(db, "ALTER TABLE t ADD COLUMN extra INT");
    CHECK(db_execute(s) == DB_STATE);
    db_finalize(s);
    expect_error(db, "MERGE INTO t USING s ON t.id = s.id WHEN MATCHED THEN UPDATE SET nope = 1", DB_NOT_FOUND);
    expect_error(db, "MERGE INTO t USING s ON t.id = s.id WHEN MATCHED THEN UPDATE SET n = 'x'", DB_TYPE);
    expect_error(db, "MERGE INTO t USING s ON t.id = s.id WHEN MATCHED AND s.n THEN DELETE", DB_TYPE);
    /* Fewer values than columns go to the first ones, as in PostgreSQL;
     * more than there are columns is refused, and fewer than a list names. */
    expect_error(db, "MERGE INTO t USING s ON t.id = s.id WHEN NOT MATCHED THEN INSERT VALUES (1, 2, 'x', NULL, 5, 6, 7)",
                 DB_TYPE);
    expect_error(db, "MERGE INTO t USING s ON t.id = s.id WHEN NOT MATCHED THEN INSERT (id, n) VALUES (1)", DB_TYPE);
    expect_error(db, "MERGE INTO t USING s ON t.id = s.id WHEN NOT MATCHED THEN DELETE", DB_SYNTAX);
    expect_error(db, "MERGE INTO t USING s ON t.id = s.id", DB_SYNTAX);
    execute(db, "CREATE VIEW tv AS SELECT * FROM t");
    expect_error(db, "MERGE INTO tv USING s ON tv.id = s.id WHEN MATCHED THEN DELETE", DB_CONSTRAINT);
    close_db(db);
    CHECK(!fault.blocks && !fault.bytes);

    /* The WAL replays MERGE as its journal entries. */
    CHECK(mkdtemp(dir) != NULL);
    db_config_init(&config);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    execute(db, "CREATE TABLE t(id INT PRIMARY KEY, n INT, tag TEXT UNIQUE)");
    execute(db, "INSERT INTO t VALUES (1, 1, 'a'), (2, 2, 'b')");
    execute(db, "CREATE TABLE s(id INT, n INT)");
    execute(db, "INSERT INTO s VALUES (1, 10), (3, 30)");
    CHECK(execute(db, "MERGE INTO t USING s ON t.id = s.id WHEN MATCHED THEN UPDATE SET n = s.n "
                      "WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.n, 'c')") == 2);
    execute(db, "BEGIN");
    CHECK(execute(db, "MERGE INTO t USING s ON t.id = s.id WHEN MATCHED THEN DELETE") == 2);
    execute(db, "ROLLBACK");
    close_db(db);
    CHECK(db_open_live(&config, dir, &db) == DB_OK);
    diagnostic_db = db;
    scalar(db, "SELECT SUM(n) FROM t", DB_BIGINT, 42);
    expect_error(db, "INSERT INTO t VALUES (4, 4, 'c')", DB_CONSTRAINT);
    close_db(db);
    sprintf(path, "%s/dsadb.pages", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.wal", dir); CHECK(unlink(path) == 0);
    sprintf(path, "%s/dsadb.keys", dir); (void)unlink(path);
    sprintf(path, "%s/dsadb.ready", dir); CHECK(rmdir(path) == 0);
    CHECK(rmdir(dir) == 0);
    printf("MERGE allocation failures checked: %lu\n", (unsigned long)failures);
}

/* A program built before db_config_t grew (or a foreign-function mirror of
 * its eight 1.0 fields) calls the plain symbols: they write and read only
 * those fields. */
static void test_config_layout(void)
{
    union { db_config_t config; unsigned char bytes[sizeof(db_config_t) + 64]; } old;
    size_t legacy, i;
    db_t *db;
    db_config_t full;
    legacy = 5 * sizeof(size_t) + 3 * sizeof(void *);
    memset(old.bytes, 0xA5, sizeof(old.bytes));
    (db_config_init)(&old.config);
    for (i = legacy; i < sizeof(old.bytes); i++) CHECK(old.bytes[i] == 0xA5);
    CHECK(old.config.memory_limit == 16UL * 1024UL * 1024UL && old.config.batch_rows == 128);
    /* The bytes past the eight fields are not read: a pool would need them
     * (torture gives every database one). */
    db = NULL;
    CHECK((db_open)(&old.config, &db) == DB_OK);
    if (!getenv("DSADB_EVICT_TORTURE"))
        CHECK(scalar_integer(db, "SELECT CAST(buffer_pool_size AS INTEGER) FROM dsadb_buffer_pool") == 0);
    CHECK(db_close(db) == DB_OK);
    /* A sized caller with the buffer pool field predates paged_secondary. */
    legacy = offsetof(db_config_t, paged_secondary);
    memset(old.bytes, 0xA5, sizeof(old.bytes));
    db_config_init_sized(&old.config, legacy);
    for (i = legacy; i < sizeof(old.bytes); i++) CHECK(old.bytes[i] == 0xA5);
    CHECK(db_open_sized(&old.config, legacy, &db) == DB_OK);
    CHECK(db_close(db) == DB_OK);
    /* Through the header: every field, the pool among them. */
    db_config_init(&full);
    CHECK(full.buffer_pool_size == 0 && full.paged_secondary == -1);
    full.paged_secondary = 3;
    CHECK(db_open(&full, &db) == DB_RANGE && db == NULL);
    for (i = 0; i < 3; i++) {
        static const char *const names[] = {"off", "on", "entries"};
        char value[8];
        full.paged_secondary = (int)i;
        CHECK(db_open(&full, &db) == DB_OK);
        CHECK(db_get_setting(db, "paged_secondary", value, sizeof(value)) == DB_OK);
        CHECK(strcmp(value, names[i]) == 0);
        CHECK(db_close(db) == DB_OK);
    }
    full.buffer_pool_size = 1024 * 1024;
    CHECK(db_open(&full, &db) == DB_OK);
    CHECK(scalar_integer(db, "SELECT CAST(buffer_pool_size AS INTEGER) FROM dsadb_buffer_pool") == 1024L * 1024L);
    CHECK(db_close(db) == DB_OK);
}

int main(void)
{
    /* The library names its commit. */
    CHECK(db_version()[0] != '\0' && !strchr(db_version(), '\''));
    test_config_layout();
    test_graph_allocations(0);
    test_graph_allocations(1);
    test_graph_allocations(2);
    test_key_order();
    test_sql2023_literals();
    test_syntax_extras();
    test_text_functions();
    test_generated_columns();
    test_foreign_keys();
    test_constraint_changes();
    test_indexes();
    test_sql_extras();
    test_index_structures();
    test_scheduler_faults();
    test_snapshot_reference_faults();
    test_hybrid_faults();
    test_deferred_constraints();
    test_regex();
    test_search_cycle();
    test_query_extras();
    test_intervals();
    test_sql_functions();
    test_triggers();
    test_updatable_views();
    test_instead_triggers();
    test_match_recognize();
    test_domains();
    test_assertions();
    test_delta_tables();
    test_primary_keys();
    test_periods();
    test_portions();
    test_versioning();
    test_drop_cascade();
    test_sequences();
    test_lateral();
    test_ordered_aggregates();
    test_binary_set_functions();
    test_replace_view();
    test_composite_types();
    test_merge();
    test_unique_constraints();
    test_alter_columns();
    test_views();
    test_grouping_sets();
    test_generated_keys();
    test_correlated_subqueries();
    test_returning_and_checks();
    test_double_precision();
    test_recursive_queries();
    test_window_functions();
    test_set_queries();
    test_query_probes();
    test_subqueries();
    test_derived_queries();
    test_create_as();
    test_indexed_tuple_predicates();
    test_ordered_values_and_tuples();
    test_existence_joins();
    test_streamed_groups();
    test_join_input_filters();
    test_profile_and_interrupt();
    test_adaptive_key_range();
    test_indexed_point_reads();
    test_schema_lifetimes();
    test_schema_allocation_failures();
    test_snapshot_scan_and_identity();
    test_expressions();
    test_tables_and_bindings();
    test_allocation_failures();
    test_insert_targets();
    test_snapshots();
    test_transactions();
    test_notifications();
    test_write_allocation_failures();
    test_live_allocations();
    test_live_index_allocations();
    test_paged_write_allocations(0);
    test_paged_write_allocations(1);
    test_limits();
    test_parser_mutations();
    test_result_reuse();
    test_relational_cursors();
    test_relational_allocations();
    test_block_cache();
    test_bounded_ordering();
    test_distinct_budget();
    test_spill_lifetimes();
    test_parameterized_top_n();
    test_hash_join_budget();
    test_named_joins();
    test_composite_join_work();
    test_sort_groups();
    test_external_aggregates();
    test_sql_extensions();
    test_varchar_upsert();
    test_computed_upsert();
    test_fixed_char();
    test_binary_strings();
    test_smallint_and_text_functions();
    test_wide_numeric();
    test_reporting_and_defaults();
    test_temporal();
    if (failed_checks) {
        printf("C API checks failed: %lu of %lu\n", failed_checks, checks);
        return EXIT_FAILURE;
    }
    printf("C API checks passed: %lu\n", checks);
    return EXIT_SUCCESS;
}
