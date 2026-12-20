/* Row-level security (PostgreSQL's CREATE POLICY). A table with row
 * security enabled shows a user who neither owns it nor is the database
 * owner only the rows its policies let through, and takes from them only
 * new rows the policies accept:
 *
 *   visible   = (USING of a permissive policy, or of another) AND (USING
 *               of each restrictive policy), FALSE without a permissive one;
 *   new rows  = the same over WITH CHECK (USING where a policy has none),
 *               violations being 42501.
 *
 * A policy applies to a command (ALL, SELECT, INSERT, UPDATE, DELETE) and
 * to roles (PUBLIC, users and roles the session holds). SELECT, and the
 * reads of other statements, read the table as (SELECT * FROM t WHERE
 * visible); UPDATE and DELETE change only visible rows; INSERT and UPDATE
 * check new rows. FORCE ROW LEVEL SECURITY applies the policies to the
 * table's owner too; the database owner is never limited.
 *
 * Two hidden tables keep them, so transactions, snapshots and the live
 * log keep them like rows:
 *   ".row_security" (tbl, forced)
 *   ".policies"     (tbl, name, permissive, command, roles, using_text, check_text)
 */
#include "internal.h"

#include <stdio.h>

#define HIDDEN_RLS "\".row_security\""
#define HIDDEN_POLICIES "\".policies\""

static int hidden(db_t *db, const char *name)
{
    return ds_rh_map_contains(&db->catalog, &name);
}

int db_rls_present(db_t *db)
{
    return hidden(db, ".row_security");
}

static db_status_t ensure(db_t *db)
{
    db_status_t status;
    status = DB_OK;
    if (!hidden(db, ".row_security"))
        status = db_sql_run(db, "CREATE TABLE " HIDDEN_RLS " (tbl VARCHAR(127) PRIMARY KEY, forced BOOLEAN NOT NULL)",
                            1, NULL, NULL);
    if (status == DB_OK && !hidden(db, ".policies"))
        status = db_sql_run(db, "CREATE TABLE " HIDDEN_POLICIES " (tbl VARCHAR(127) NOT NULL, name VARCHAR(63) NOT NULL, "
                            "permissive BOOLEAN NOT NULL, command VARCHAR(6) NOT NULL, roles TEXT NOT NULL, "
                            "using_text TEXT, check_text TEXT, PRIMARY KEY (tbl, name))", 1, NULL, NULL);
    return status;
}

static db_table_t *entry(db_t *db, const char *key)
{
    db_table_t **found;
    found = key ? (db_table_t **)ds_rh_map_get(&db->catalog, &key) : NULL;
    return found ? *found : NULL;
}

static int base_table(const db_table_t *t)
{
    return t && !t->sequence && !t->view_text && t->name[0] != '.' && !t->info;
}

typedef struct found_row {
    int found;
    long value;
    char *text;
} found_row_t;

static db_status_t count_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    found_row_t *f;
    (void)db;
    f = (found_row_t *)user;
    f->found = 1;
    if (b->column_count && b->columns[0].valid[r] && b->columns[0].type == DB_BOOLEAN)
        f->value = b->columns[0].integers[r];
    return DB_OK;
}

static const char *const commands[] = {"ALL", "SELECT", "INSERT", "UPDATE", "DELETE"};

/* A policy's condition must be a BOOLEAN of the table's rows. */
static db_status_t validate(db_t *db, const char *key, const char *text)
{
    db_sql_text_t b;
    db_stmt_t *s;
    db_status_t status;
    int saved;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT 1 FROM ");
    db_sql_qualified(&b, key);
    db_sql_put(&b, " WHERE (");
    db_sql_put(&b, text);
    db_sql_put(&b, ")");
    if (b.failed) {
        db_free(db, b.data);
        return db_alloc_error(db);
    }
    saved = db->internal_auth;
    db->internal_auth = 1;
    status = db_prepare(db, b.data, &s);
    db->internal_auth = saved;
    if (status == DB_OK) db_finalize(s);
    db_free(db, b.data);
    return status;
}

/* CREATE POLICY, ALTER POLICY, DROP POLICY, and ALTER TABLE ... ROW LEVEL
 * SECURITY. */
db_status_t db_policy(db_stmt_t *s)
{
    db_t *db;
    db_table_t *t;
    db_sql_text_t b;
    found_row_t f;
    db_status_t status;
    db = s->db;
    t = entry(db, s->table_name);
    if (!base_table(t) || t->temporary) return db_fail(db, DB_NOT_FOUND, 0, "unknown table");
    status = db_check_owner(db, s->table_name);
    if (status != DB_OK) return status;
    status = ensure(db);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    if (s->policy_action >= 4) {
        /* ENABLE, DISABLE, FORCE, NO FORCE ROW LEVEL SECURITY. */
        memset(&f, 0, sizeof(f));
        db_sql_put(&b, "SELECT forced FROM " HIDDEN_RLS " WHERE tbl = ");
        db_sql_quoted(&b, s->table_name, '\'');
        status = db_sql_run_text(db, &b, 1, count_row, &f);
        if (status == DB_OK) {
            b.size = 0;
            if (s->policy_action == 5) {
                db_sql_put(&b, "DELETE FROM " HIDDEN_RLS " WHERE tbl = ");
                db_sql_quoted(&b, s->table_name, '\'');
            } else if (s->policy_action == 4 && !f.found) {
                db_sql_put(&b, "INSERT INTO " HIDDEN_RLS " VALUES (");
                db_sql_quoted(&b, s->table_name, '\'');
                db_sql_put(&b, ", FALSE)");
            } else if (s->policy_action == 6 || s->policy_action == 7) {
                /* FORCE enables row security too, as it is one flag here. */
                if (f.found) {
                    db_sql_put(&b, s->policy_action == 6 ? "UPDATE " HIDDEN_RLS " SET forced = TRUE WHERE tbl = " :
                               "UPDATE " HIDDEN_RLS " SET forced = FALSE WHERE tbl = ");
                    db_sql_quoted(&b, s->table_name, '\'');
                } else if (s->policy_action == 6) {
                    db_sql_put(&b, "INSERT INTO " HIDDEN_RLS " VALUES (");
                    db_sql_quoted(&b, s->table_name, '\'');
                    db_sql_put(&b, ", TRUE)");
                }
            }
            if (b.size) status = db_sql_run_text(db, &b, 1, NULL, NULL);
        }
        db_free(db, b.data);
        if (status == DB_OK) db->resolution_serial++;
        return status;
    }
    memset(&f, 0, sizeof(f));
    db_sql_put(&b, "SELECT permissive FROM " HIDDEN_POLICIES " WHERE tbl = ");
    db_sql_quoted(&b, s->table_name, '\'');
    db_sql_put(&b, " AND name = ");
    db_sql_quoted(&b, s->policy_name, '\'');
    status = db_sql_run_text(db, &b, 1, count_row, &f);
    if (status == DB_OK && s->policy_action == 1 && f.found)
        status = db_fail_state(db, "42710", DB_CONSTRAINT, 0, "a policy of that name exists on the table");
    if (status == DB_OK && s->policy_action != 1 && !f.found && !(s->policy_action == 3 && s->if_exists))
        status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, "unknown policy");
    if (status == DB_OK && s->policy_action == 2 && s->new_name) {
        found_row_t taken;
        memset(&taken, 0, sizeof(taken));
        b.size = 0;
        db_sql_put(&b, "SELECT permissive FROM " HIDDEN_POLICIES " WHERE tbl = ");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, " AND name = ");
        db_sql_quoted(&b, s->new_name, '\'');
        status = db_sql_run_text(db, &b, 1, count_row, &taken);
        if (status == DB_OK && taken.found)
            status = db_fail_state(db, "42710", DB_CONSTRAINT, 0, "a policy of that name exists on the table");
    }
    if (status == DB_OK && s->policy_action == 2 && !s->new_name && f.found) {
        /* ALTER POLICY ... USING on INSERT, WITH CHECK on SELECT or DELETE. */
        found_row_t command;
        memset(&command, 0, sizeof(command));
        b.size = 0;
        db_sql_put(&b, "SELECT command = 'INSERT', command IN ('SELECT', 'DELETE') FROM " HIDDEN_POLICIES " WHERE tbl = ");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, " AND name = ");
        db_sql_quoted(&b, s->policy_name, '\'');
        status = db_sql_run_text(db, &b, 1, count_row, &command);
        if (status == DB_OK && command.value && s->policy_using)
            status = db_fail(db, DB_SYNTAX, 0, "only WITH CHECK applies to INSERT");
    }
    if (status == DB_OK && s->policy_using) status = validate(db, s->table_name, s->policy_using);
    if (status == DB_OK && s->policy_check) status = validate(db, s->table_name, s->policy_check);
    if (status != DB_OK) {
        db_free(db, b.data);
        return status;
    }
    b.size = 0;
    if (s->policy_action == 1) {
        db_sql_put(&b, "INSERT INTO " HIDDEN_POLICIES " VALUES (");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, s->policy_name, '\'');
        db_sql_put(&b, s->policy_restrictive ? ", FALSE, '" : ", TRUE, '");
        db_sql_put(&b, commands[s->policy_command]);
        db_sql_put(&b, "', ");
        db_sql_quoted(&b, s->policy_roles ? s->policy_roles : "PUBLIC", '\'');
        db_sql_put(&b, ", ");
        if (s->policy_using) db_sql_quoted(&b, s->policy_using, '\'');
        else db_sql_put(&b, "NULL");
        db_sql_put(&b, ", ");
        if (s->policy_check) db_sql_quoted(&b, s->policy_check, '\'');
        else db_sql_put(&b, "NULL");
        db_sql_put(&b, ")");
    } else if (s->policy_action == 3) {
        if (!f.found) {
            db_free(db, b.data);
            return DB_OK;
        }
        db_sql_put(&b, "DELETE FROM " HIDDEN_POLICIES " WHERE tbl = ");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, " AND name = ");
        db_sql_quoted(&b, s->policy_name, '\'');
    } else {
        int any;
        any = 0;
        db_sql_put(&b, "UPDATE " HIDDEN_POLICIES " SET ");
        if (s->new_name) {
            db_sql_put(&b, "name = ");
            db_sql_quoted(&b, s->new_name, '\'');
            any = 1;
        }
        if (s->policy_roles) {
            db_sql_put(&b, any ? ", roles = " : "roles = ");
            db_sql_quoted(&b, s->policy_roles, '\'');
            any = 1;
        }
        if (s->policy_using) {
            db_sql_put(&b, any ? ", using_text = " : "using_text = ");
            db_sql_quoted(&b, s->policy_using, '\'');
            any = 1;
        }
        if (s->policy_check) {
            db_sql_put(&b, any ? ", check_text = " : "check_text = ");
            db_sql_quoted(&b, s->policy_check, '\'');
            any = 1;
        }
        if (!any) {
            db_free(db, b.data);
            return DB_OK;
        }
        db_sql_put(&b, " WHERE tbl = ");
        db_sql_quoted(&b, s->table_name, '\'');
        db_sql_put(&b, " AND name = ");
        db_sql_quoted(&b, s->policy_name, '\'');
    }
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    if (status == DB_OK) {
        db->rls_serial++;
        db->resolution_serial++;
    }
    return status;
}

/* DROP TABLE and ALTER TABLE ... RENAME TO: the table's row security and
 * policies go or follow. */
db_status_t db_policy_follow(db_t *db, const char *key, const char *new_key)
{
    db_sql_text_t b;
    db_status_t status;
    int round;
    if (!db_rls_present(db) || !key) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    status = DB_OK;
    for (round = 0; status == DB_OK && round < 2; round++) {
        b.size = 0;
        if (new_key) {
            db_sql_put(&b, round ? "UPDATE " HIDDEN_POLICIES " SET tbl = " : "UPDATE " HIDDEN_RLS " SET tbl = ");
            db_sql_quoted(&b, new_key, '\'');
        } else db_sql_put(&b, round ? "DELETE FROM " HIDDEN_POLICIES : "DELETE FROM " HIDDEN_RLS);
        db_sql_put(&b, " WHERE tbl = ");
        db_sql_quoted(&b, key, '\'');
        if (round && !hidden(db, ".policies")) break;
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    db_free(db, b.data);
    db->rls_serial++;
    db->resolution_serial++;
    return status;
}

typedef struct gather {
    db_t *db;
    int command;
    db_sql_text_t permissive, restrictive, check_permissive, check_restrictive;
    int permissive_count, restrictive_count, check_permissive_count, check_restrictive_count;
    db_status_t status;
} gather_t;

/* Whether a policy's role list (a comma-separated list of quoted names,
 * or PUBLIC) names the session's user or a role it holds. */
static int for_session(db_t *db, const char *roles, size_t size)
{
    char name[128];
    size_t at, n;
    at = 0;
    while (at < size) {
        while (at < size && (roles[at] == ',' || roles[at] == ' ')) at++;
        n = 0;
        if (at < size && roles[at] == '"') {
            at++;
            while (at < size && n < sizeof(name) - 1) {
                if (roles[at] == '"') {
                    if (at + 1 < size && roles[at + 1] == '"') { name[n++] = '"'; at += 2; continue; }
                    at++;
                    break;
                }
                name[n++] = roles[at++];
            }
        } else {
            while (at < size && roles[at] != ',' && n < sizeof(name) - 1) name[n++] = roles[at++];
        }
        name[n] = '\0';
        if (!n) continue;
        if (!strcmp(name, "PUBLIC") || db_session_holds(db, name)) return 1;
    }
    return 0;
}

static void add_term(db_sql_text_t *b, int *count, const char *text, size_t size, const char *joiner)
{
    if ((*count)++) db_sql_put(b, joiner);
    db_sql_put(b, "(");
    db_sql_add(b, text, size);
    db_sql_put(b, ")");
}

static db_status_t policy_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    gather_t *g;
    const db_text_t *command, *roles, *using_text, *check_text;
    int permissive, matches, has_using, has_check;
    g = (gather_t *)user;
    permissive = (int)b->columns[0].integers[r];
    command = &b->columns[1].texts[r];
    roles = &b->columns[2].texts[r];
    has_using = b->columns[3].valid[r];
    has_check = b->columns[4].valid[r];
    using_text = &b->columns[3].texts[r];
    check_text = &b->columns[4].texts[r];
    matches = (command->size == 3 && !memcmp(command->data, "ALL", 3)) ||
              (command->size == strlen(commands[g->command]) &&
               !memcmp(command->data, commands[g->command], command->size));
    if (!matches || !for_session(db, roles->data, roles->size)) return DB_OK;
    if (has_using)
        add_term(permissive ? &g->permissive : &g->restrictive,
                 permissive ? &g->permissive_count : &g->restrictive_count, using_text->data, using_text->size,
                 permissive ? " OR " : " AND ");
    if (has_check || has_using) {
        const db_text_t *text;
        text = has_check ? check_text : using_text;
        add_term(permissive ? &g->check_permissive : &g->check_restrictive,
                 permissive ? &g->check_permissive_count : &g->check_restrictive_count, text->data, text->size,
                 permissive ? " OR " : " AND ");
    }
    return DB_OK;
}

/* Whether row security limits the session on the table for command (1
 * SELECT .. 4 DELETE), and if so the conditions: *visible the rows it may
 * read or change, *accepted the new rows it may write (each NULL when it
 * does not apply; db_alloc'd). */
db_status_t db_rls_conditions(db_t *db, const char *key, int command, char **visible, char **accepted)
{
    db_sql_text_t b, out;
    found_row_t f;
    gather_t g;
    db_status_t status;
    *visible = *accepted = NULL;
    if (!db_rls_present(db) || db->internal_auth || db_is_owner_user(db_current_user(db))) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    memset(&f, 0, sizeof(f));
    db_sql_put(&b, "SELECT forced FROM " HIDDEN_RLS " WHERE tbl = ");
    db_sql_quoted(&b, key, '\'');
    status = db_sql_run_text(db, &b, 1, count_row, &f);
    if (status != DB_OK || !f.found) {
        db_free(db, b.data);
        return status;
    }
    if (!f.value) {
        /* The table's owner reads and writes it whole, unless FORCE. */
        if (db_check_owner(db, key) == DB_OK) {
            db_free(db, b.data);
            return DB_OK;
        }
        db_clear_error(db);
    }
    memset(&g, 0, sizeof(g));
    g.db = db;
    g.command = command;
    g.permissive.db = g.restrictive.db = g.check_permissive.db = g.check_restrictive.db = db;
    b.size = 0;
    if (hidden(db, ".policies")) {
        db_sql_put(&b, "SELECT permissive, command, roles, using_text, check_text FROM " HIDDEN_POLICIES
                   " WHERE tbl = ");
        db_sql_quoted(&b, key, '\'');
        db_sql_put(&b, " ORDER BY name");
        status = db_sql_run_text(db, &b, 1, policy_row, &g);
    }
    db_free(db, b.data);
    memset(&out, 0, sizeof(out));
    out.db = db;
    /* A term the buffers could not hold would leave a condition short. */
    if (status == DB_OK && (g.permissive.failed || g.restrictive.failed || g.check_permissive.failed ||
                            g.check_restrictive.failed))
        status = db_alloc_error(db);
    if (status == DB_OK) {
        /* No permissive policy: no rows. */
        db_sql_put(&out, "(");
        if (g.permissive_count) db_sql_add(&out, g.permissive.data, g.permissive.size);
        else db_sql_put(&out, "FALSE");
        db_sql_put(&out, ")");
        if (g.restrictive_count) {
            db_sql_put(&out, " AND ");
            db_sql_add(&out, g.restrictive.data, g.restrictive.size);
        }
        if (out.failed) status = db_alloc_error(db);
        else *visible = out.data;
        memset(&out, 0, sizeof(out));
        out.db = db;
        db_sql_put(&out, "(");
        if (g.check_permissive_count) db_sql_add(&out, g.check_permissive.data, g.check_permissive.size);
        else db_sql_put(&out, "FALSE");
        db_sql_put(&out, ")");
        if (g.check_restrictive_count) {
            db_sql_put(&out, " AND ");
            db_sql_add(&out, g.check_restrictive.data, g.check_restrictive.size);
        }
        if (status == DB_OK && out.failed) status = db_alloc_error(db);
        else if (status == DB_OK) *accepted = out.data;
        else db_free(db, out.data);
    }
    db_free(db, g.permissive.data);
    db_free(db, g.restrictive.data);
    db_free(db, g.check_permissive.data);
    db_free(db, g.check_restrictive.data);
    if (status != DB_OK) {
        db_free(db, *visible);
        db_free(db, *accepted);
        *visible = *accepted = NULL;
    }
    return status;
}
