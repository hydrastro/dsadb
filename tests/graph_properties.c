/* A C GRAPH_TABLE statement must never read a stale property binding. */
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "graph_properties.c:%d: %s (%s)\n", \
    __LINE__, #x, db_last_error(db)->message); exit(EXIT_FAILURE); } } while (0)
#define DEFINE(field) "CREATE PROPERTY GRAPH g VERTEX TABLES (p KEY(id) LABEL node PROPERTIES (" \
    field " AS measure)) EDGE TABLES (e KEY(id) SOURCE KEY(a) REFERENCES p(id) " \
    "DESTINATION KEY(b) REFERENCES p(id) LABEL link PROPERTIES (weight))"
#define QUERY "WITH v AS (SELECT * FROM GRAPH_TABLE(g MATCH (a IS node)-[r IS link]->(b IS node) " \
    "COLUMNS(a.measure AS src,r.weight AS length,b.measure AS dst))) SELECT * FROM v"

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

static void row(db_t *db, db_stmt_t *s, long src, long dst)
{
    const db_batch_t *b;
    CHECK(db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->row_count == 1 && b->column_count == 3);
    CHECK(b->columns[0].valid[0] && b->columns[0].integers[0] == src);
    CHECK(b->columns[1].valid[0] && b->columns[1].integers[0] == 8);
    CHECK(b->columns[2].valid[0] && b->columns[2].integers[0] == dst);
    CHECK(db_next(s, &b) == DB_DONE);
}

static void stale(db_t *db, db_stmt_t *s)
{
    db_reset(s);
    CHECK(db_execute(s) == DB_STATE);
    CHECK(strstr(db_last_error(db)->message, "prepare again") != NULL);
}

int main(void)
{
    db_t *db;
    db_stmt_t *old, *newer, *restored, *restricted;
    const db_batch_t *b;
    if (db_open(NULL, &db) != DB_OK) return EXIT_FAILURE;
    exec(db, "CREATE TABLE p (id INTEGER PRIMARY KEY,first INTEGER,second INTEGER)");
    exec(db, "CREATE TABLE e (id INTEGER PRIMARY KEY,a INTEGER,b INTEGER,weight INTEGER)");
    exec(db, "INSERT INTO p VALUES (1,10,110),(2,20,220)");
    exec(db, "INSERT INTO e VALUES (80,1,2,8)");
    exec(db, DEFINE("first"));
    old = prepare(db, QUERY);
    row(db, old, 10, 20);
    db_reset(old);
    exec(db, "UPDATE p SET first=11 WHERE id=1");
    row(db, old, 11, 20); /* Data changes alone do not stale the field binding. */

    exec(db, "BEGIN");
    exec(db, "SAVEPOINT edit");
    exec(db, "DROP PROPERTY GRAPH g");
    exec(db, DEFINE("second")); /* Only the property changed, not the label, tables or matched rows. */
    stale(db, old);
    newer = prepare(db, QUERY);
    row(db, newer, 110, 220);
    exec(db, "ROLLBACK TO edit");
    stale(db, newer);
    restored = prepare(db, QUERY);
    row(db, restored, 11, 20);
    db_finalize(old);
    db_finalize(newer);
    db_finalize(restored);
    exec(db, "ROLLBACK");

    exec(db, "CREATE ROLE reader");
    exec(db, "GRANT SELECT(id,first) ON p TO reader");
    exec(db, "GRANT SELECT(id,a,b,weight) ON e TO reader");
    exec(db, "SET SESSION AUTHORIZATION reader");
    restricted = prepare(db, QUERY);
    row(db, restricted, 11, 20);
    exec(db, "SET SESSION AUTHORIZATION DEFAULT");
    exec(db, "ALTER TABLE p ENABLE ROW LEVEL SECURITY");
    exec(db, "CREATE POLICY visible_p ON p USING (id=1)");
    exec(db, "SET SESSION AUTHORIZATION reader");
    stale(db, restricted);
    db_finalize(restricted);
    restricted = prepare(db, QUERY);
    CHECK(db_execute(restricted) == DB_OK);
    CHECK(db_next(restricted, &b) == DB_DONE);
    exec(db, "SET SESSION AUTHORIZATION DEFAULT");
    exec(db, "REVOKE SELECT(first) ON p FROM reader");
    exec(db, "SET SESSION AUTHORIZATION reader");
    stale(db, restricted);
    db_finalize(restricted);
    restricted = NULL;
    CHECK(db_prepare(db, QUERY, &restricted) == DB_DENIED && restricted == NULL);
    CHECK(!strcmp(db_last_error(db)->sqlstate, "42501"));
    exec(db, "SET SESSION AUTHORIZATION DEFAULT");
    CHECK(db_integrity_check(db) == DB_OK);
    if (db_close(db) != DB_OK) return EXIT_FAILURE;
    puts("Graph properties C: prepared alias rebind, rollback, live data change, policy and revoke passed");
    return EXIT_SUCCESS;
}
