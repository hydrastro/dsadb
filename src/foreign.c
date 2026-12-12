/* SQL/MED foreign tables (ISO/IEC 9075-9), in PostgreSQL's spelling, with
 * the file wrapper of PostgreSQL's file_fdw:
 *
 *   CREATE EXTENSION file_fdw;     (or CREATE FOREIGN DATA WRAPPER file_fdw)
 *   CREATE SERVER files FOREIGN DATA WRAPPER file_fdw;
 *   CREATE FOREIGN TABLE t (columns) SERVER files
 *       OPTIONS (filename '/data/t.csv', format 'csv', header 'true');
 *   CREATE USER MAPPING FOR CURRENT_USER SERVER files;
 *
 * A foreign table reads its file each time a statement reads the table,
 * with COPY's reader (src/copy.c): text or CSV, COPY's options. It is never
 * written. Its columns are an empty table's; the hidden table ".foreign"
 * keeps wrappers, servers, user mappings and the tables' options:
 *
 *   kind     WRAPPER, SERVER, MAPPING or TABLE
 *   name     the wrapper's, server's or table's; a mapping's user@server
 *   parent   a server's wrapper; a table's or a mapping's server
 *   options  a wrapper's handler; a file table's options as COPY's
 *   file     a file table's file
 *   written  the OPTIONS as written: name 'value', ...
 *
 * A wrapper named file_fdw, or whose handler is file_fdw_handler, reads
 * files; a table of another wrapper's server can be made but not read. */
#include "internal.h"

#include <stdio.h>

#define HIDDEN_FOREIGN "\".foreign\""

int db_foreign_present(db_t *db)
{
    const char *name;
    name = ".foreign";
    return ds_rh_map_contains(&db->catalog, &name);
}

static db_status_t ensure(db_t *db)
{
    if (db_foreign_present(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " HIDDEN_FOREIGN " (kind VARCHAR(8) NOT NULL, name VARCHAR(160) NOT NULL, "
                      "parent VARCHAR(160), options TEXT, file TEXT, written TEXT, PRIMARY KEY (kind, name))",
                      1, NULL, NULL);
}

static db_status_t run(db_t *db, db_sql_text_t *b)
{
    db_status_t status;
    status = b->failed ? db_alloc_error(db) : db_sql_run(db, b->data, 1, NULL, NULL);
    b->size = 0;
    if (b->data) b->data[0] = '\0';
    return status;
}

static void put_text(db_sql_text_t *b, const char *text)
{
    if (text) db_sql_quoted(b, text, '\'');
    else db_sql_put(b, "NULL");
}

/* One catalog row: parent, options, file, written. */
typedef struct found {
    int found;
    char *field[4];
} found_t;

static db_status_t found_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    found_t *f;
    size_t k;
    f = (found_t *)user;
    if (f->found) return DB_OK;
    f->found = 1;
    for (k = 0; k < 4 && k < b->column_count; k++) {
        if (!b->columns[k].valid[r]) continue;
        f->field[k] = db_copy(db, b->columns[k].texts[r].data, b->columns[k].texts[r].size);
        if (!f->field[k]) return db_alloc_error(db);
    }
    return DB_OK;
}

static void found_free(db_t *db, found_t *f)
{
    size_t k;
    for (k = 0; k < 4; k++) db_free(db, f->field[k]);
    memset(f, 0, sizeof(*f));
}

static db_status_t lookup(db_t *db, const char *kind, const char *name, found_t *out)
{
    db_sql_text_t b;
    db_status_t status;
    memset(out, 0, sizeof(*out));
    if (!db_foreign_present(db)) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT parent, options, file, written FROM " HIDDEN_FOREIGN " WHERE kind = ");
    db_sql_quoted(&b, kind, '\'');
    db_sql_put(&b, " AND name = ");
    db_sql_quoted(&b, name, '\'');
    status = b.failed ? db_alloc_error(db) : db_sql_run(db, b.data, 1, found_row, out);
    db_free(db, b.data);
    return status;
}

int db_is_foreign_table(db_t *db, const char *key)
{
    found_t f;
    int found;
    if (!key || key[0] == '.' || !db_foreign_present(db)) return 0;
    if (lookup(db, "TABLE", key, &f) != DB_OK) {
        db_clear_error(db);
        return 0;
    }
    found = f.found;
    found_free(db, &f);
    return found;
}

static int file_wrapper(const char *name, const char *handler)
{
    return !strcmp(name, "file_fdw") || (handler && !strcmp(handler, "file_fdw_handler"));
}

/* *file: -1 when there is no such server, 1 when its wrapper reads files,
 * 0 for another wrapper's. */
db_status_t db_foreign_server(db_t *db, const char *server, int *file)
{
    found_t s, w;
    db_status_t status;
    *file = -1;
    memset(&w, 0, sizeof(w));
    status = lookup(db, "SERVER", server, &s);
    if (status == DB_OK && s.found) status = lookup(db, "WRAPPER", s.field[0] ? s.field[0] : "", &w);
    if (status == DB_OK && s.found) *file = file_wrapper(s.field[0] ? s.field[0] : "", w.field[1]);
    found_free(db, &s);
    found_free(db, &w);
    return status;
}

static const char *noun(const char *kind)
{
    return !strcmp(kind, "SERVER") ? "server" : !strcmp(kind, "MAPPING") ? "user mapping" : "foreign-data wrapper";
}

/* user mapping for "u" <what> for server "s", or server "s" <what>. */
static void describe(char *out, const char *kind, const char *name, const char *what)
{
    const char *at;
    int n;
    if (!strcmp(kind, "MAPPING")) {
        at = strrchr(name, '@');
        n = at ? (int)(at - name) : (int)strlen(name);
        if (n > 60) n = 60;
        sprintf(out, "user mapping for \"%.*s\" %s for server \"%.60s\"", n, name, what, at ? at + 1 : "");
    } else sprintf(out, "%s \"%.60s\" %s", noun(kind), name, what);
}

/* The options as written of a wrapper, server or mapping (ALTER). */
db_status_t db_foreign_options(db_t *db, const char *kind, const char *name, char **written)
{
    found_t f;
    db_status_t status;
    char message[200];
    *written = NULL;
    status = lookup(db, kind, name, &f);
    if (status == DB_OK && !f.found) {
        describe(message, kind, name, "does not exist");
        status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
    }
    if (status == DB_OK) {
        *written = f.field[3];
        f.field[3] = NULL;
    }
    found_free(db, &f);
    return status;
}

db_status_t db_foreign_table_options(db_t *db, const char *key, char **server, char **written)
{
    found_t f;
    db_status_t status;
    *server = *written = NULL;
    status = lookup(db, "TABLE", key, &f);
    if (status == DB_OK && !f.found) status = db_fail_state(db, "42809", DB_TYPE, 0, "not a foreign table");
    if (status == DB_OK) {
        *server = f.field[0];
        *written = f.field[3];
        f.field[0] = f.field[3] = NULL;
    }
    found_free(db, &f);
    return status;
}

/* A foreign table's file and COPY options, read as the statement runs. */
db_status_t db_foreign_source(db_t *db, const char *key, char **file, char **options)
{
    found_t table, server, wrapper;
    db_status_t status;
    char message[160];
    const char *name;
    *file = *options = NULL;
    memset(&server, 0, sizeof(server));
    memset(&wrapper, 0, sizeof(wrapper));
    status = lookup(db, "TABLE", key, &table);
    if (status == DB_OK && !table.found) status = db_fail(db, DB_NOT_FOUND, 0, "unknown foreign table");
    if (status == DB_OK) status = lookup(db, "SERVER", table.field[0] ? table.field[0] : "", &server);
    if (status == DB_OK && !server.found)
        status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, "the foreign table's server does not exist");
    name = server.field[0] ? server.field[0] : "";
    if (status == DB_OK) status = lookup(db, "WRAPPER", name, &wrapper);
    if (status == DB_OK && !file_wrapper(name, wrapper.field[1])) {
        sprintf(message, wrapper.field[1] ? "foreign-data wrapper \"%.60s\" cannot be used here" :
                "foreign-data wrapper \"%.60s\" has no handler", name);
        status = db_fail_state(db, wrapper.field[1] ? "0A000" : "55000", DB_STATE, 0, message);
    }
    if (status == DB_OK && !table.field[2])
        status = db_fail_state(db, "HV002", DB_SYNTAX, 0,
                               "either filename or program is required for file_fdw foreign tables");
    if (status == DB_OK) {
        *file = table.field[2];
        *options = table.field[1];
        table.field[2] = table.field[1] = NULL;
    }
    found_free(db, &table);
    found_free(db, &server);
    found_free(db, &wrapper);
    return status;
}

/* SHOW CREATE TABLE's tail: SERVER s OPTIONS (...). */
db_status_t db_foreign_ddl(db_t *db, const char *key, db_sql_text_t *b)
{
    found_t f;
    db_status_t status;
    status = lookup(db, "TABLE", key, &f);
    if (status == DB_OK && f.found) {
        db_sql_put(b, "\nSERVER ");
        db_sql_quoted(b, f.field[0] ? f.field[0] : "", '"');
        if (f.field[3]) {
            db_sql_put(b, "\nOPTIONS (");
            db_sql_put(b, f.field[3]);
            db_sql_put(b, ")");
        }
    }
    found_free(db, &f);
    return status;
}

static db_status_t name_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    char *name;
    if (!b->columns[0].valid[r]) return DB_OK;
    name = db_copy(db, b->columns[0].texts[r].data, b->columns[0].texts[r].size);
    if (!name || ds_vec_push((ds_vec_t *)user, &name) != DS_OK) {
        db_free(db, name);
        return db_alloc_error(db);
    }
    return DB_OK;
}

/* DROP of a wrapper or a server: what depends on it is refused, or with
 * CASCADE goes with it, its foreign tables as DROP FOREIGN TABLE ... CASCADE. */
static db_status_t drop_dependents(db_t *db, db_stmt_t *s, db_sql_text_t *b)
{
    ds_vec_t tables;
    found_t child;
    char *name, message[200];
    db_status_t status;
    int wrapper;
    wrapper = !strcmp(s->foreign_kind, "WRAPPER");
    memset(&child, 0, sizeof(child));
    db_sql_put(b, "SELECT name, NULL, NULL, NULL FROM " HIDDEN_FOREIGN " WHERE parent = ");
    db_sql_quoted(b, s->foreign_name, '\'');
    db_sql_put(b, wrapper ? " AND kind = 'SERVER'" : " AND kind IN ('TABLE', 'MAPPING')");
    status = b->failed ? db_alloc_error(db) : db_sql_run(db, b->data, 1, found_row, &child);
    b->size = 0;
    if (status == DB_OK && child.found && s->drop_behavior != DROP_CASCADE) {
        sprintf(message, "cannot drop %s %.60s because other objects depend on it", noun(s->foreign_kind),
                s->foreign_name);
        status = db_fail_state(db, "2BP01", DB_CONSTRAINT, 0, message);
    }
    found_free(db, &child);
    if (status != DB_OK) return status;
    ds_vec_init(&tables, sizeof(char *), &db->context);
    db_sql_put(b, "SELECT name FROM " HIDDEN_FOREIGN " WHERE kind = 'TABLE' AND parent ");
    if (wrapper) {
        db_sql_put(b, "IN (SELECT name FROM " HIDDEN_FOREIGN " WHERE kind = 'SERVER' AND parent = ");
        db_sql_quoted(b, s->foreign_name, '\'');
        db_sql_put(b, ")");
    } else {
        db_sql_put(b, "= ");
        db_sql_quoted(b, s->foreign_name, '\'');
    }
    status = b->failed ? db_alloc_error(db) : db_sql_run(db, b->data, 1, name_row, &tables);
    b->size = 0;
    while (ds_vec_size(&tables)) {
        ds_vec_pop(&tables, &name);
        if (status == DB_OK) {
            db_sql_put(b, "DROP FOREIGN TABLE IF EXISTS ");
            db_sql_qualified(b, name);
            db_sql_put(b, " CASCADE");
            status = run(db, b);
        }
        db_free(db, name);
    }
    ds_vec_destroy(&tables);
    if (status == DB_OK && wrapper) {
        db_sql_put(b, "DELETE FROM " HIDDEN_FOREIGN " WHERE kind = 'MAPPING' AND parent IN "
                   "(SELECT name FROM " HIDDEN_FOREIGN " WHERE kind = 'SERVER' AND parent = ");
        db_sql_quoted(b, s->foreign_name, '\'');
        db_sql_put(b, ")");
        status = run(db, b);
        if (status == DB_OK) {
            db_sql_put(b, "DELETE FROM " HIDDEN_FOREIGN " WHERE kind = 'SERVER' AND parent = ");
            db_sql_quoted(b, s->foreign_name, '\'');
            status = run(db, b);
        }
    } else if (status == DB_OK) {
        db_sql_put(b, "DELETE FROM " HIDDEN_FOREIGN " WHERE kind = 'MAPPING' AND parent = ");
        db_sql_quoted(b, s->foreign_name, '\'');
        status = run(db, b);
    }
    return status;
}

/* CREATE (1), DROP (2) and ALTER ... OPTIONS (3) of a wrapper, a server or
 * a user mapping (ST_FOREIGN), and ALTER FOREIGN TABLE ... OPTIONS. */
db_status_t db_foreign(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    found_t f, up;
    db_status_t status;
    const char *kind;
    char message[200];
    db = s->db;
    if (!db_is_owner_user(db_current_user(db)))
        return db_fail_state(db, "42501", DB_DENIED, 0, "foreign data needs the database owner");
    status = ensure(db);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    memset(&up, 0, sizeof(up));
    kind = s->foreign_kind;
    status = lookup(db, kind, s->foreign_name, &f);
    if (status == DB_OK && s->foreign_action == 1) {
        if (f.found && !s->if_not_exists) {
            describe(message, kind, s->foreign_name, "already exists");
            status = db_fail_state(db, "42710", DB_CONSTRAINT, 0, message);
        }
        if (status == DB_OK && !f.found && s->foreign_parent) {
            /* A server's wrapper, a mapping's server. */
            const char *above;
            above = !strcmp(kind, "SERVER") ? "WRAPPER" : "SERVER";
            status = lookup(db, above, s->foreign_parent, &up);
            if (status == DB_OK && !up.found) {
                describe(message, above, s->foreign_parent, "does not exist");
                status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
            }
        }
        if (status == DB_OK && !f.found) {
            db_sql_put(&b, "INSERT INTO " HIDDEN_FOREIGN " VALUES (");
            db_sql_quoted(&b, kind, '\'');
            db_sql_put(&b, ", ");
            db_sql_quoted(&b, s->foreign_name, '\'');
            db_sql_put(&b, ", ");
            put_text(&b, s->foreign_parent);
            db_sql_put(&b, ", ");
            put_text(&b, !strcmp(kind, "WRAPPER") ? s->foreign_handler : NULL);
            db_sql_put(&b, ", NULL, ");
            put_text(&b, s->foreign_written);
            db_sql_put(&b, ")");
            status = run(db, &b);
        }
    } else if (status == DB_OK && s->foreign_action == 2) {
        if (!f.found && !s->if_exists) {
            describe(message, kind, s->foreign_name, "does not exist");
            status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
        }
        if (status == DB_OK && f.found && strcmp(kind, "MAPPING")) status = drop_dependents(db, s, &b);
        if (status == DB_OK && f.found) {
            db_sql_put(&b, "DELETE FROM " HIDDEN_FOREIGN " WHERE kind = ");
            db_sql_quoted(&b, kind, '\'');
            db_sql_put(&b, " AND name = ");
            db_sql_quoted(&b, s->foreign_name, '\'');
            status = run(db, &b);
        }
    } else if (status == DB_OK) {
        /* ALTER: the options as written, and a file table's as COPY's. */
        if (!f.found) {
            describe(message, kind, s->foreign_name, "does not exist");
            status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
        }
        if (status == DB_OK) {
            db_sql_put(&b, "UPDATE " HIDDEN_FOREIGN " SET written = ");
            put_text(&b, s->foreign_written);
            if (!strcmp(kind, "TABLE")) {
                db_sql_put(&b, ", options = ");
                put_text(&b, s->foreign_options);
                db_sql_put(&b, ", file = ");
                put_text(&b, s->foreign_file);
            }
            db_sql_put(&b, " WHERE kind = ");
            db_sql_quoted(&b, kind, '\'');
            db_sql_put(&b, " AND name = ");
            db_sql_quoted(&b, s->foreign_name, '\'');
            status = run(db, &b);
        }
    }
    found_free(db, &f);
    found_free(db, &up);
    db_free(db, b.data);
    if (status == DB_OK) db->resolution_serial++;
    return status;
}

/* CREATE FOREIGN TABLE made the table: its row. DROP FOREIGN TABLE: the
 * row goes. RENAME: it follows. */
db_status_t db_foreign_follow(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    db_status_t status;
    db = s->db;
    memset(&b, 0, sizeof(b));
    b.db = db;
    if (s->kind == ST_CREATE) {
        status = ensure(db);
        if (status == DB_OK) {
            db_sql_put(&b, "INSERT INTO " HIDDEN_FOREIGN " VALUES ('TABLE', ");
            db_sql_quoted(&b, s->table_name, '\'');
            db_sql_put(&b, ", ");
            put_text(&b, s->foreign_parent);
            db_sql_put(&b, ", ");
            put_text(&b, s->foreign_options);
            db_sql_put(&b, ", ");
            put_text(&b, s->foreign_file);
            db_sql_put(&b, ", ");
            put_text(&b, s->foreign_written);
            db_sql_put(&b, ")");
            status = run(db, &b);
        }
    } else if (s->kind == ST_DROP) {
        db_sql_put(&b, "DELETE FROM " HIDDEN_FOREIGN " WHERE kind = 'TABLE' AND name = ");
        db_sql_quoted(&b, s->table_name, '\'');
        status = run(db, &b);
    } else {
        db_sql_put(&b, "UPDATE " HIDDEN_FOREIGN " SET name = ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, " WHERE kind = 'TABLE' AND name = ");
        db_sql_quoted(&b, s->table_name, '\'');
        status = run(db, &b);
    }
    db_free(db, b.data);
    db->resolution_serial++;
    return status;
}
