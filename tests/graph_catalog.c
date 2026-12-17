/* Native catalog contracts, independent of the named graph query adapter. */
#include "graph_catalog.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "graph_catalog.c:%d: %s\n", \
    __LINE__, #x); return 1; } } while (0)
#define DDL "CREATE PROPERTY GRAPH g VERTEX TABLES (v KEY (id)) " \
    "EDGE TABLES (e KEY (id) SOURCE KEY (src) REFERENCES v (id) DESTINATION KEY (dst) REFERENCES v (id))"

static void run(db_t *db, const char *sql, const char *state)
{
    db_stmt_t *s;
    db_status_t rc;
    s = NULL;
    rc = db_prepare(db, sql, &s);
    if (rc == DB_OK) rc = db_execute(s);
    if (state ? rc == DB_OK || strcmp(db_last_error(db)->sqlstate, state) : rc != DB_OK) {
        fprintf(stderr, "%s -> %s (%s), expected %s\n", sql, db_last_error(db)->sqlstate,
                db_last_error(db)->message, state ? state : "success");
        exit(EXIT_FAILURE);
    }
    db_finalize(s);
}

static int verify(db_t *db)
{
    db_named_graph_t g;
    CHECK(db_graph_definition_get(db, "g", &g) == DB_OK);
    CHECK(!strcmp(g.vertex_table, "v") && !strcmp(g.vertex_id, "id"));
    CHECK(!strcmp(g.edge_table, "e") && !strcmp(g.edge_id, "id"));
    CHECK(!strcmp(g.edge_src, "src") && !strcmp(g.edge_dst, "dst"));
    return 0;
}

#define MULTI "CREATE PROPERTY GRAPH gm VERTEX TABLES (" \
    "people KEY (id) LABEL person, cities KEY (id) LABEL city, shops KEY (id) LABEL shop) EDGE TABLES (" \
    "lives KEY (id) SOURCE KEY (pid) REFERENCES people (id) DESTINATION KEY (cid) REFERENCES cities (id) LABEL lives_in," \
    "visits KEY (id) SOURCE KEY (pid) REFERENCES people (id) DESTINATION KEY (sid) REFERENCES shops (id) LABEL visited)"

static int verify_multi(db_t *db)
{
    db_named_graph_edge_t route, again;
    db_named_graph_t legacy;
    CHECK(db_graph_definition_get(db, "gm", &legacy) == DB_STATE);
    CHECK(!strcmp(db_last_error(db)->sqlstate, "0A000") && !legacy.vertex_table[0]);
    CHECK(db_graph_edge_get(db, "gm", "person", "lives_in", "city", &route) == DB_OK);
    CHECK(!strcmp(route.src_table, "people") && !strcmp(route.dst_table, "cities"));
    CHECK(!strcmp(route.edge_table, "lives") && !strcmp(route.edge_src, "pid"));
    CHECK(!strcmp(route.src_id, "id") && !strcmp(route.dst_id, "id"));
    CHECK(!strcmp(route.edge_id, "id") && !strcmp(route.edge_dst, "cid"));
    CHECK(db_graph_edge_get(db, "gm", "person", "lives_in", "city", &again) == DB_OK);
    CHECK(!memcmp(&route, &again, sizeof(route)));
    CHECK(db_graph_edge_get(db, "gm", "person", "visited", "shop", &route) == DB_OK);
    CHECK(!strcmp(route.dst_table, "shops") && !strcmp(route.edge_table, "visits"));
    CHECK(db_graph_edge_get(db, "gm", "person", "lives_in", "shop", &route) == DB_NOT_FOUND);
    CHECK(!route.dst_table[0]);
    return 0;
}

static int multi(db_t *db)
{
    db_named_graph_edge_t e;
    unsigned long version;
    run(db, "CREATE TABLE people(id INTEGER PRIMARY KEY)", NULL);
    run(db, "CREATE TABLE cities(id INTEGER PRIMARY KEY)", NULL);
    run(db, "CREATE TABLE shops(id INTEGER PRIMARY KEY)", NULL);
    run(db, "CREATE TABLE lives(id INTEGER PRIMARY KEY,pid INTEGER,cid INTEGER)", NULL);
    run(db, "CREATE TABLE visits(id INTEGER PRIMARY KEY,pid INTEGER,sid INTEGER)", NULL);
    run(db, "BEGIN", NULL);
    run(db, MULTI, NULL);
    CHECK(verify_multi(db) == 0);
    run(db, "ROLLBACK", NULL);
    CHECK(db_graph_edge_get(db, "gm", "person", "lives_in", "city", &e) == DB_NOT_FOUND);
    run(db, MULTI, NULL);
    run(db, "CREATE PROPERTY GRAPH invalid VERTEX TABLES (people KEY (id) LABEL person,"
            "cities KEY (id) LABEL person) EDGE TABLES (lives KEY (id) SOURCE KEY (pid) "
            "REFERENCES people (id) DESTINATION KEY (cid) REFERENCES cities (id))", "42710");
    run(db, "CREATE PROPERTY GRAPH invalid VERTEX TABLES (people KEY (id), cities KEY (id)) "
            "EDGE TABLES (lives KEY (id) SOURCE KEY (pid) REFERENCES people (id) "
            "DESTINATION KEY (cid) REFERENCES shops (id))", "42830");
    CHECK(db_graph_edge_get(db, "invalid", "people", "lives", "cities", &e) == DB_NOT_FOUND);
    run(db, MULTI, "42710");
    run(db, "DROP TABLE shops CASCADE", "2BP01");
    run(db, "ALTER TABLE cities RENAME TO new_cities", "2BP01");
    run(db, "ALTER TABLE visits RENAME COLUMN sid TO area", "2BP01");
    run(db, "BEGIN", NULL);
    run(db, "SAVEPOINT keep", NULL);
    run(db, "DROP PROPERTY GRAPH gm", NULL);
    run(db, "ALTER TABLE cities RENAME TO new_cities", NULL);
    CHECK(db_graph_edge_get(db, "gm", "person", "lives_in", "city", &e) == DB_NOT_FOUND);
    run(db, "CREATE PROPERTY GRAPH gm VERTEX TABLES (people KEY (id) LABEL person,"
            "shops KEY (id) LABEL city) EDGE TABLES (visits KEY (id) SOURCE KEY (pid) "
            "REFERENCES people (id) DESTINATION KEY (sid) REFERENCES shops (id) LABEL lives_in)", NULL);
    CHECK(db_graph_edge_get(db, "gm", "person", "lives_in", "city", &e) == DB_OK);
    CHECK(!strcmp(e.dst_table, "shops") && !strcmp(e.edge_table, "visits"));
    version = db->resolution_serial;
    run(db, "ROLLBACK TO keep", NULL);
    CHECK(db->resolution_serial != version);
    CHECK(verify_multi(db) == 0);
    run(db, "COMMIT", NULL);
    run(db, "CREATE ROLE graph_test_reader", NULL);
    run(db, "GRANT SELECT ON people TO graph_test_reader", NULL);
    run(db, "GRANT SELECT ON cities TO graph_test_reader", NULL);
    run(db, "GRANT SELECT ON lives TO graph_test_reader", NULL);
    run(db, "SET SESSION AUTHORIZATION graph_test_reader", NULL);
    CHECK(db_graph_edge_get(db, "gm", "person", "lives_in", "city", &e) == DB_OK);
    CHECK(db_graph_edge_get(db, "gm", "person", "visited", "shop", &e) == DB_DENIED);
    CHECK(!e.edge_table[0]);
    run(db, "SELECT * FROM public.\".property_graph_members\"", "42P01");
    run(db, "SET SESSION AUTHORIZATION DEFAULT", NULL);
    return 0;
}

static int old_fixture(db_t *db)
{
    db_named_graph_edge_t e;
    db_named_graph_t old;
    /* Old-format row, on disk without a writer migration. */
    CHECK(db_sql_run(db, "CREATE TABLE \".property_graphs\"(name VARCHAR(63) PRIMARY KEY,"
                        "vertex_table VARCHAR(63), vertex_id VARCHAR(63), edge_table VARCHAR(63),"
                        "edge_id VARCHAR(63),edge_src VARCHAR(63),edge_dst VARCHAR(63))",
                     1, NULL, NULL) == DB_OK);
    CHECK(db_sql_run(db, "INSERT INTO \".property_graphs\" VALUES ('old','v','id','e','id','src','dst')",
                     1, NULL, NULL) == DB_OK);
    CHECK(db_graph_definition_get(db, "old", &old) == DB_OK);
    CHECK(!strcmp(old.vertex_table, "v") && !strcmp(old.edge_table, "e"));
    CHECK(db_graph_edge_get(db, "old", "v", "e", "v", &e) == DB_OK);
    CHECK(!strcmp(e.edge_dst, "dst"));
    return 0;
}

typedef struct output {
    db_t *db;
    char sql[16384];
    size_t bytes, graphs;
    int stop;
} output_t;

static db_status_t backup_piece(void *user, const char *sql, size_t size)
{
    output_t *o;
    o = (output_t *)user;
    if (size >= 22 && !memcmp(sql, "CREATE PROPERTY GRAPH ", 22)) {
        if (o->db->internal_auth) return DB_DENIED;
        ++o->graphs;
        if (o->stop) return DB_CANCELLED;
    }
    if (size >= sizeof(o->sql) - o->bytes) return DB_LIMIT;
    memcpy(o->sql + o->bytes, sql, size);
    o->bytes += size;
    o->sql[o->bytes] = 0;
    return DB_OK;
}

static int backup(db_t *db)
{
    output_t out, repeat;
    const char *table, *first, *second, *last, *label;
    memset(&out, 0, sizeof(out));
    out.db = db;
    CHECK(db_dump(db, backup_piece, &out) == DB_OK);
    table = strstr(out.sql, "CREATE TABLE \"visits\"");
    first = strstr(out.sql, "CREATE PROPERTY GRAPH \"g\"");
    second = strstr(out.sql, "CREATE PROPERTY GRAPH \"gm\"");
    last = strstr(out.sql, "CREATE PROPERTY GRAPH \"old\"");
    CHECK(out.graphs == 3 && table && first && second && last);
    CHECK(table < first && first < second && second < last);
    label = strstr(second, "LABEL \"lives_in\"");
    CHECK(label && label < last);
    CHECK(strstr(last, "SOURCE KEY (\"src\") REFERENCES \"public\".\"v\" (\"id\")") != NULL);
    memset(&repeat, 0, sizeof(repeat));
    repeat.db = db;
    CHECK(db_dump(db, backup_piece, &repeat) == DB_OK);
    CHECK(repeat.bytes == out.bytes && !memcmp(repeat.sql, out.sql, out.bytes));
    memset(&repeat, 0, sizeof(repeat));
    repeat.db = db;
    repeat.stop = 1;
    CHECK(db_dump(db, backup_piece, &repeat) == DB_CANCELLED);
    CHECK(!db->internal_auth && repeat.graphs == 1);
    return 0;
}

int main(int argc, char **argv)
{
    db_t *db, *old;
    db_named_graph_t g;
    db_stmt_t *tagged;
    CHECK(argc == 3);
    CHECK(db_open_live(NULL, argv[1], &db) == DB_OK);
    run(db, "CREATE TABLE v(id INTEGER PRIMARY KEY)", NULL);
    run(db, "CREATE TABLE e(id INTEGER PRIMARY KEY,src INTEGER,dst INTEGER)", NULL);
    CHECK(multi(db) == 0);
    CHECK(db_prepare(db, DDL, &tagged) == DB_OK);
    CHECK(!strcmp(db_command_tag(tagged), "CREATE PROPERTY GRAPH"));
    db_finalize(tagged);
    CHECK(db_prepare(db, "DROP PROPERTY GRAPH g", &tagged) == DB_OK);
    CHECK(!strcmp(db_command_tag(tagged), "DROP PROPERTY GRAPH"));
    db_finalize(tagged);
    run(db, "BEGIN", NULL);
    run(db, DDL, NULL);
    CHECK(verify(db) == 0);
    run(db, "ROLLBACK", NULL);
    CHECK(db_graph_definition_get(db, "g", &g) == DB_NOT_FOUND);
    CHECK(!g.vertex_table[0]);
    run(db, "BEGIN READ ONLY", NULL);
    run(db, DDL, "25006");
    run(db, "ROLLBACK", NULL);
    run(db, DDL, NULL);
    run(db, DDL, "42710");
    run(db, "ALTER TABLE e ADD COLUMN label TEXT", NULL);
    run(db, "ALTER TABLE e RENAME COLUMN dst TO other", "2BP01");
    run(db, "ALTER TABLE v RENAME TO other", "2BP01");
    run(db, "ALTER TABLE e DROP COLUMN dst CASCADE", "2BP01");
    run(db, "ALTER TABLE e ALTER COLUMN dst TYPE BIGINT", "2BP01");
    run(db, "DROP TABLE v CASCADE", "2BP01");
    run(db, "DROP TABLE e, v", "2BP01");
    run(db, "BEGIN", NULL);
    run(db, "SAVEPOINT s", NULL);
    run(db, "DROP PROPERTY GRAPH g RESTRICT", NULL);
    CHECK(db_graph_definition_get(db, "g", &g) == DB_NOT_FOUND);
    run(db, "DROP TABLE e", NULL);
    run(db, "CREATE TABLE e(id INTEGER PRIMARY KEY,src INTEGER,dst INTEGER)", NULL);
    run(db, "ROLLBACK TO s", NULL);
    CHECK(verify(db) == 0);
    run(db, "COMMIT", NULL);
    run(db, "CREATE SCHEMA other", NULL);
    run(db, "CREATE TABLE other.v(id INTEGER PRIMARY KEY)", NULL);
    run(db, "CREATE TABLE other.e(id INTEGER PRIMARY KEY, src INTEGER, dst INTEGER)", NULL);
    run(db, "SET SCHEMA other", NULL);
    CHECK(verify(db) == 0);
    run(db, "DROP TABLE e", NULL);
    CHECK(verify(db) == 0);
    run(db, "SET SCHEMA public", NULL);
    /* The SQL surface does not expose graph storage, even to the owner. */
    run(db, "SELECT * FROM \"public\".\".property_graphs\"", "42P01");
    run(db, "SELECT * FROM dsadb.public.\".property_graphs\"", "42P01");
    run(db, "CREATE TABLE public.\".not_user_table\" (id INTEGER)", "42P01");

    /* Double-quoted SQL identifiers are not string literals. Backslashes
     * and apostrophes survive both string literal modes and catalog binds. */
    run(db, "SET standard_conforming_strings = off", NULL);
    run(db, "CREATE TABLE \"Vertex\\group's\" (\"vertex id\" INTEGER PRIMARY KEY)", NULL);
    run(db, "CREATE PROPERTY GRAPH \"Graph\\name's.1\" "
            "VERTEX TABLES (\"Vertex\\group's\" KEY (\"vertex id\")) EDGE TABLES "
            "(e KEY (id) SOURCE KEY (src) REFERENCES \"Vertex\\group's\" (\"vertex id\") "
            "DESTINATION KEY (dst) REFERENCES \"Vertex\\group's\" (\"vertex id\"))", NULL);
    CHECK(db_graph_definition_get(db, "Graph\\name's.1", &g) == DB_OK);
    CHECK(!strcmp(g.vertex_table, "Vertex\\group's") && !strcmp(g.vertex_id, "vertex id"));
    run(db, "SET standard_conforming_strings = on", NULL);
    CHECK(db_graph_definition_get(db, "Graph\\name's.1", &g) == DB_OK);
    run(db, "DROP TABLE \"Vertex\\group's\"", "2BP01");
    run(db, "DROP PROPERTY GRAPH \"Graph\\name's.1\"", NULL);
    run(db, "DROP TABLE \"Vertex\\group's\"", NULL);
    run(db, "CREATE ROLE ann", NULL);
    run(db, "GRANT SELECT (id) ON v TO ann", NULL);
    run(db, "GRANT SELECT (id, src) ON e TO ann", NULL);
    run(db, "SET SESSION AUTHORIZATION ann", NULL);
    run(db, "SELECT * FROM public.\".property_graphs\"", "42P01");
    run(db, "UPDATE dsadb.public.\".property_graphs\" SET name='ignored'", "42P01");
    CHECK(db_graph_definition_get(db, "g", &g) == DB_DENIED);
    CHECK(!g.edge_dst[0]);
    run(db, "DROP PROPERTY GRAPH g", "42501");
    run(db, "SET SESSION AUTHORIZATION DEFAULT", NULL);
    run(db, "GRANT SELECT (dst) ON e TO ann", NULL);
    run(db, "SET SESSION AUTHORIZATION ann", NULL);
    CHECK(verify(db) == 0);
    run(db, "SET SESSION AUTHORIZATION DEFAULT", NULL);
    run(db, "REVOKE SELECT (dst) ON e FROM ann", NULL);
    run(db, "SET SESSION AUTHORIZATION ann", NULL);
    CHECK(db_graph_definition_get(db, "g", &g) == DB_DENIED);
    run(db, "SET SESSION AUTHORIZATION DEFAULT", NULL);
    CHECK(db_close(db) == DB_OK);

    CHECK(db_open_live(NULL, argv[1], &db) == DB_OK);
    CHECK(verify(db) == 0);
    run(db, "DROP TABLE e RESTRICT", "2BP01");
    CHECK(verify_multi(db) == 0);
    CHECK(old_fixture(db) == 0);
    CHECK(backup(db) == 0);
    run(db, "SELECT * FROM public.\".property_graph_members\"", "42P01");
    CHECK(db_save_snapshot(db, argv[2]) == DB_OK);
    CHECK(db_vacuum_indexed(db) == DB_OK);
    CHECK(db_close(db) == DB_OK);
    CHECK(db_open_live_reader(NULL, argv[1], &old) == DB_OK);
    CHECK(verify(old) == 0);
    CHECK(verify_multi(old) == 0);
    CHECK(db_graph_definition_get(old, "old", &g) == DB_OK);
    CHECK(backup(old) == 0);
    CHECK(db_close(old) == DB_OK);
    CHECK(db_open_snapshot_reader(NULL, argv[2], &old) == DB_OK);
    CHECK(backup(old) == 0);
    CHECK(db_open_live(NULL, argv[1], &db) == DB_OK);
    run(db, "DROP PROPERTY GRAPH g", NULL);
    run(db, "DROP TABLE e", "2BP01");
    run(db, "DROP PROPERTY GRAPH old", NULL);
    CHECK(db_graph_definition_get(db, "g", &g) == DB_NOT_FOUND);
    CHECK(verify(old) == 0);
    CHECK(db_close(old) == DB_OK);
    run(db, "ALTER TABLE e RENAME COLUMN dst TO other", NULL);
    run(db, "DROP TABLE v", NULL);
    CHECK(db_close(db) == DB_OK);
    CHECK(db_open_live(NULL, argv[1], &db) == DB_OK);
    CHECK(db_graph_definition_get(db, "g", &g) == DB_NOT_FOUND);
    CHECK(db_close(db) == DB_OK);
    puts("Property graph catalog dependencies, role checks and durable rollback/reopen passed");
    return 0;
}
