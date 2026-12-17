/* Whole logical backup is owner-only, even for roles with table SELECT. */
#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "graph_dump_auth.c:%d: %s (%s)\n", \
    __LINE__, #x, db_last_error(db)->message); exit(EXIT_FAILURE); } } while (0)

typedef struct output {
    db_t *db;
    size_t written, row_chunks;
} output_t;

static db_status_t count(void *user, const char *text, size_t size)
{
    output_t *out;
    out = (output_t *)user;
    /* Observe the callback boundary directly, without re-entering the handle. */
    if (out->db->internal_auth) return DB_DENIED;
    if (size >= 12 && !memcmp(text, "INSERT INTO ", 12)) out->row_chunks++;
    out->written += size;
    return DB_OK;
}

static void exec(db_t *db, const char *sql)
{
    db_stmt_t *s;
    CHECK(db_prepare(db, sql, &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
}

int main(void)
{
    db_t *db;
    output_t out;
    memset(&out, 0, sizeof(out));
    if (db_open(NULL, &db) != DB_OK) return EXIT_FAILURE;
    out.db = db;
    exec(db, "CREATE TABLE fixtures(id INTEGER PRIMARY KEY)");
    exec(db, "INSERT INTO fixtures VALUES (1),(2)");
    exec(db, "CREATE ROLE graph_dump_reader");
    exec(db, "GRANT SELECT ON fixtures TO graph_dump_reader");
    exec(db, "ALTER TABLE fixtures ENABLE ROW LEVEL SECURITY");
    exec(db, "CREATE POLICY visible ON fixtures USING (id=1)");
    exec(db, "SET SESSION AUTHORIZATION graph_dump_reader");
    CHECK(db_dump(db, count, &out) == DB_DENIED);
    CHECK(!strcmp(db_last_error(db)->sqlstate, "42501") && out.written == 0);
    exec(db, "SET SESSION AUTHORIZATION DEFAULT");
    CHECK(db_dump(db, count, &out) == DB_OK && out.written != 0 && out.row_chunks == 1);
    if (db_close(db) != DB_OK) return EXIT_FAILURE;
    puts("Logical dump owner authorization and zero writes on denial passed");
    return EXIT_SUCCESS;
}
