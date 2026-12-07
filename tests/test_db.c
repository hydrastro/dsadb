#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
static db_t *diagnostic_db;

static void check(int ok, const char *expression, int line)
{
    const db_error_t *error;
    checks++;
    if (ok) return;
    fprintf(stderr, "test_db.c:%d: %s\n", line, expression);
    error = db_last_error(diagnostic_db);
    if (error != NULL)
        fprintf(stderr, "%s at %lu: %s\n", db_status_name(error->code),
                (unsigned long)error->offset, error->message);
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
    CHECK(db_execute(stmt) == DB_OK);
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
        CHECK(batch->columns[0].type == type);
        CHECK(batch->columns[0].integers[0] == expected);
    }
    CHECK(db_next(stmt, &batch) == DB_DONE);
    db_finalize(stmt);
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
    expect_error(db, "SELECT 2147483648", DB_RANGE);
    expect_error(db, "SELECT 2147483647+1", DB_RANGE);
    expect_error(db, "SELECT -2147483648-1", DB_RANGE);
    expect_error(db, "SELECT -(-2147483648)", DB_RANGE);
    expect_error(db, "SELECT -2147483648 / -1", DB_RANGE);
    expect_error(db, "SELECT 65536 * 65536", DB_RANGE);
    expect_error(db, "SELECT 1/0", DB_RANGE);
    expect_error(db, "SELECT 1 + TRUE", DB_TYPE);
    expect_error(db, "SELECT '1' = 1", DB_TYPE);
    expect_error(db, "SELECT 1 WHERE 1", DB_TYPE);
    expect_error(db, "SELECT NOT 1", DB_TYPE);
    expect_error(db, "SELECT *", DB_TYPE);
    expect_error(db, "SELECT 1; SELECT 2", DB_SYNTAX);
    expect_error(db, "SELECT 1 /*unfinished", DB_SYNTAX);
    expect_error(db, "SELECT 'unfinished", DB_SYNTAX);
    expect_error(db, "SELECT 1 ORDER BY 1", DB_SYNTAX);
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
    expect_error(db, "INSERT INTO t VALUES (1)", DB_TYPE);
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
    CHECK(before.used == after.used);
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
        "SELECT (1 + (2 * 3)) / 0 /* tail */", "EXPLAIN SELECT id FROM t WHERE id = ?"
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

int main(void)
{
    test_expressions();
    test_tables_and_bindings();
    test_allocation_failures();
    test_limits();
    test_parser_mutations();
    printf("C API checks passed: %lu\n", checks);
    return EXIT_SUCCESS;
}
