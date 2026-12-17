/* A C prepared statement must never read a graph's old mapping. */
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "graph_table.c:%d: %s (%s)\n", \
    __LINE__, #x, db_last_error(db)->message); exit(EXIT_FAILURE); } } while (0)
#define DEFINE(edges) "CREATE PROPERTY GRAPH g VERTEX TABLES (p KEY(id),c KEY(id)) " \
    "EDGE TABLES (" edges " KEY(id) SOURCE KEY(a) REFERENCES p(id) " \
    "DESTINATION KEY(b) REFERENCES c(id) LABEL edge)"
#define QUERY "SELECT * FROM GRAPH_TABLE(g MATCH (v IS p)-[e IS edge]->(w IS c) " \
    "COLUMNS (v.id AS source,e.id AS edge,w.id AS dest))"

static db_stmt_t *prepare(db_t *db, const char *sql)
{
    db_stmt_t *s;
    CHECK(db_prepare(db, sql, &s) == DB_OK);
    return s;
}

static void exec(db_t *db, const char *sql)
{
    db_stmt_t *s;
    s = prepare(db, sql);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
}

static void row(db_t *db, db_stmt_t *s, long expected)
{
    const db_batch_t *b;
    CHECK(db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->row_count == 1 && b->column_count == 3);
    CHECK(b->columns[0].valid[0] && b->columns[0].integers[0] == 1);
    CHECK(b->columns[1].valid[0] && b->columns[1].integers[0] == expected);
    CHECK(b->columns[2].valid[0] && b->columns[2].integers[0] == 2);
    CHECK(db_next(s, &b) == DB_DONE);
}

static void stale(db_t *db, db_stmt_t *s)
{
    CHECK(db_execute(s) == DB_STATE);
    CHECK(strstr(db_last_error(db)->message, "prepare again") != NULL);
}

int main(void)
{
    db_t *db;
    db_stmt_t *old, *newer, *restored;
    if (db_open(NULL, &db) != DB_OK) return EXIT_FAILURE;
    exec(db, "CREATE TABLE p (id INTEGER PRIMARY KEY)");
    exec(db, "CREATE TABLE c (id INTEGER PRIMARY KEY)");
    exec(db, "CREATE TABLE e0 (id INTEGER PRIMARY KEY,a INTEGER,b INTEGER)");
    exec(db, "CREATE TABLE e1 (id INTEGER PRIMARY KEY,a INTEGER,b INTEGER)");
    exec(db, "INSERT INTO p VALUES (1)");
    exec(db, "INSERT INTO c VALUES (2)");
    exec(db, "INSERT INTO e0 VALUES (10,1,2)");
    exec(db, "INSERT INTO e1 VALUES (90,1,2)");
    exec(db, DEFINE("e0"));
    old = prepare(db, QUERY);
    row(db, old, 10);
    exec(db, "BEGIN");
    exec(db, "SAVEPOINT edit");
    exec(db, "DROP PROPERTY GRAPH g");
    exec(db, DEFINE("e1"));
    stale(db, old);
    newer = prepare(db, QUERY);
    row(db, newer, 90);
    exec(db, "ROLLBACK TO edit");
    stale(db, newer);
    restored = prepare(db, QUERY);
    row(db, restored, 10);
    exec(db, "ROLLBACK");
    db_finalize(restored);
    db_finalize(newer);
    db_finalize(old);
    CHECK(db_integrity_check(db) == DB_OK);
    if (db_close(db) != DB_OK) return EXIT_FAILURE;
    puts("graph table C prepared mapping invalidation passed");
    return EXIT_SUCCESS;
}
