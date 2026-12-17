/* Native ownership, denial/absence and allocator-failure contracts. */
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "graph_inspect.c:%d: %s (%s)\n", \
    __LINE__, #x, db_last_error(db)->message); exit(EXIT_FAILURE); } } while (0)

typedef struct fault {
    size_t calls, blocks, fail;
} fault_t;

static void *allocate(size_t bytes, void *u)
{
    fault_t *f;
    void *p;
    f = (fault_t *)u;
    if (++f->calls >= f->fail && f->fail) return NULL;
    p = malloc(bytes);
    if (p) ++f->blocks;
    return p;
}

static void release(void *p, void *u)
{
    fault_t *f;
    f = (fault_t *)u;
    if (p) --f->blocks;
    free(p);
}

static void exec(db_t *db, const char *sql)
{
    db_stmt_t *s;
    CHECK(db_prepare(db, sql, &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
}

static int empty(const db_graph_definition_t *out)
{
    const unsigned char *p;
    size_t i;
    p = (const unsigned char *)out;
    for (i = 0; i < sizeof(*out); i++) if (p[i]) return 0;
    return 1;
}

int main(void)
{
    db_t *db;
    db_config_t config;
    db_graph_definition_t out;
    fault_t f;
    memset(&f, 0, sizeof(f));
    db_config_init(&config);
    config.allocate = allocate;
    config.release = release;
    config.allocator_user = &f;
    if (db_open(&config, &db) != DB_OK) return EXIT_FAILURE;
    exec(db, "CREATE TABLE v(id INTEGER PRIMARY KEY,note TEXT)");
    exec(db, "CREATE TABLE e(id INTEGER PRIMARY KEY,a INTEGER,b INTEGER)");
    exec(db, "CREATE PROPERTY GRAPH g VERTEX TABLES (v KEY(id) LABEL node) "
             "EDGE TABLES (e KEY(id) SOURCE KEY(a) REFERENCES v(id) "
             "DESTINATION KEY(b) REFERENCES v(id) LABEL link)");
    CHECK(db_graph_inspect(db, "g", &out) == DB_OK);
    CHECK(out.vertex_count == 1 && out.edge_count == 1 && !strcmp(out.vertices[0].label, "node"));
    CHECK(!strcmp(out.edges[0].source_key, "a") && !strcmp(out.edges[0].destination_label, "node"));

    /* Failing internal catalog allocation is not hidden as a denied lookup. */
    f.fail = f.calls + 1;
    CHECK(db_graph_inspect(db, "g", &out) == DB_NOMEM && empty(&out));
    f.fail = 0;
    CHECK(db_graph_inspect(db, "g", &out) == DB_OK);
    CHECK(db_graph_inspect(db, "missing", &out) == DB_NOT_FOUND && empty(&out));
    CHECK(!strcmp(db_last_error(db)->sqlstate, "42704"));

    exec(db, "CREATE ROLE inspector");
    exec(db, "GRANT SELECT(id) ON v TO inspector");
    exec(db, "GRANT SELECT(id,a) ON e TO inspector");
    exec(db, "SET SESSION AUTHORIZATION inspector");
    memset(&out, 0xFF, sizeof(out));
    CHECK(db_graph_inspect(db, "g", &out) == DB_DENIED && empty(&out));
    CHECK(!strcmp(db_last_error(db)->sqlstate, "42501"));
    exec(db, "SET SESSION AUTHORIZATION DEFAULT");
    exec(db, "GRANT SELECT(b) ON e TO inspector");
    exec(db, "SET SESSION AUTHORIZATION inspector");
    CHECK(db_graph_inspect(db, "g", &out) == DB_OK && out.edge_count == 1);
    exec(db, "SET SESSION AUTHORIZATION DEFAULT");
    exec(db, "DROP PROPERTY GRAPH g");
    if (db_close(db) != DB_OK || f.blocks) return EXIT_FAILURE;
    /* The structure still holds valid, owned strings after DROP and close. */
    if (strcmp(out.edges[0].label, "link") || strcmp(out.edges[0].destination_key, "b"))
        return EXIT_FAILURE;
    puts("Graph metadata native copy, fail-closed output and allocator recovery passed");
    return EXIT_SUCCESS;
}
