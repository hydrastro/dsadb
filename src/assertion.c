#include "internal.h"
#include <stdio.h>

/* Assertions (SQL:2023 F521): conditions over the whole database, which
 * may read any table. A data change checks, at the end of the outermost
 * statement, the immediate assertions whose text names a table it changed;
 * COMMIT checks the deferred ones for the whole transaction. A violation
 * undoes the statement (or rolls back the transaction at COMMIT). */

static const char *const modes[] = {
    "NOT DEFERRABLE CHECK (", "DEFERRABLE INITIALLY IMMEDIATE CHECK (", "DEFERRABLE INITIALLY DEFERRED CHECK ("
};

int db_is_assertion(const db_table_t *t)
{
    return t->view_text && !strncmp(t->view_text, "ASSERTION ", 10);
}

db_status_t db_assertion_parse(const char *text, int *deferrable, int *deferred, const char **condition,
                               size_t *length)
{
    size_t i, n, size;
    text += 10;
    size = strlen(text);
    for (i = 0; i < 3; i++) {
        n = strlen(modes[i]);
        if (size > n && !strncmp(text, modes[i], n) && text[size - 1] == ')') {
            *deferrable = i > 0;
            *deferred = i == 2;
            *condition = text + n;
            *length = size - n - 1;
            return DB_OK;
        }
    }
    return DB_CORRUPT;
}

int db_assertion_deferred(const db_t *db, const db_table_t *assertion)
{
    const char *condition;
    size_t length;
    int deferrable, deferred, set;
    if (db_assertion_parse(assertion->view_text, &deferrable, &deferred, &condition, &length) != DB_OK) return 0;
    if (deferrable && db->transaction && db_constraint_mode(db, assertion, &set)) return set;
    return deferred;
}

/* The condition as a query: false is a violation, unknown is not. */
db_status_t db_assertion_holds(db_t *db, const db_table_t *assertion)
{
    db_stmt_t *s;
    const db_batch_t *batch = NULL;
    const char *condition;
    char *sql, message[120];
    size_t length;
    int deferrable, deferred, holds;
    db_scope_t scope;
    db_status_t status;
    status = db_assertion_parse(assertion->view_text, &deferrable, &deferred, &condition, &length);
    if (status != DB_OK) return db_fail(db, DB_CORRUPT, 0, "invalid stored assertion");
    sql = (char *)db_alloc(db, length + 11);
    if (!sql) return db_alloc_error(db);
    memcpy(sql, "SELECT (", 8);
    memcpy(sql + 8, condition, length);
    strcpy(sql + 8 + length, ")");
    db_scope_enter(db, &scope, assertion->name);
    status = db_prepare(db, sql, &s);
    db_scope_leave(db, &scope);
    db_free(db, sql);
    if (status != DB_OK) return status;
    holds = 1;
    status = db_execute(s);
    if (status == DB_OK) status = db_next(s, &batch);
    if (status == DB_ROW) {
        if (batch->columns[0].type != DB_BOOLEAN && batch->columns[0].type != DB_NULL)
            status = db_fail(db, DB_TYPE, 0, "an assertion's condition must be BOOLEAN");
        else {
            holds = !batch->columns[0].valid[0] || batch->columns[0].integers[0];
            status = DB_OK;
        }
    } else if (status == DB_DONE) status = DB_OK;
    db_finalize(s);
    if (status == DB_OK && !holds) {
        sprintf(message, "assertion %.63s violated", assertion->name);
        status = db_fail(db, DB_CONSTRAINT, 0, message);
    }
    return status;
}

/* Whether text reads table, directly or through the views and functions
 * it names (conservatively: any word of a text counts). */
static int reads(db_t *db, db_stmt_t *s, const char *text, const char *table, int depth)
{
    db_table_t *t;
    size_t cursor;
    const void *key;
    void *value;
    if (db_text_mentions(s, text, table)) return 1;
    cursor = 0;
    while (depth < 16 && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (t->view_text && !db_is_assertion(t) && !db_is_trigger(t) && !db_is_domain(t) && !db_is_schema(t) &&
            db_text_mentions(s, text, t->name) && reads(db, s, t->view_text, table, depth + 1)) return 1;
    }
    return 0;
}

/* Whether the changes from journal entry mark on wrote rows text reads. */
static int changed(db_t *db, size_t mark, db_stmt_t *s, const char *text)
{
    db_change_t *entry;
    size_t i;
    for (i = mark; i < ds_vec_size(&db->journal); i++) {
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->kind != ST_INSERT && entry->kind != ST_UPDATE && entry->kind != ST_DELETE &&
            entry->kind != ST_TRUNCATE) continue;
        if (reads(db, s, text, entry->table->name, 0)) return 1;
    }
    return 0;
}

static db_status_t check_tables(db_t *db, size_t mark, db_stmt_t *s);

/* deferred 0: the immediate assertions after a statement whose changes
 * start at journal entry mark; 1: the deferred ones at COMMIT; with only,
 * that assertion (SET CONSTRAINTS ... IMMEDIATE). */
db_status_t db_check_assertions(db_t *db, size_t mark, int deferred, const db_table_t *only)
{
    db_stmt_t *s;
    db_table_t *t;
    size_t cursor;
    const void *key;
    void *value;
    db_status_t status;
    if (!db->has_assertions) return DB_OK;
    status = db_statement_new(db, &s);
    if (status != DB_OK) return status;
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (!db_is_assertion(t) || (only ? t != only : db_assertion_deferred(db, t) != deferred)) continue;
        if (changed(db, mark, s, t->view_text)) status = db_assertion_holds(db, t);
    }
    if (status == DB_OK && !deferred && !only) status = check_tables(db, mark, s);
    db_finalize(s);
    return status;
}

/* A CHECK with a subquery (F671): no row of t makes it false; with hi,
 * no row whose ROW_ID is from lo to hi. */
static db_status_t rows_hold(db_t *db, const db_table_t *t, const db_check_t *check, unsigned long lo,
                             unsigned long hi)
{
    db_stmt_t *s;
    const db_batch_t *batch = NULL;
    const char *condition, *bare, *c;
    char *sql, *at, message[192];
    db_scope_t scope;
    db_status_t status;
    int holds;
    condition = db_check_condition(check->text);
    bare = db_bare_name(t->name);
    sql = (char *)db_alloc(db, strlen(condition) + 2 * strlen(bare) + 120);
    if (!sql) return db_alloc_error(db);
    at = sql;
    strcpy(at, "SELECT NOT EXISTS (SELECT 1 FROM \"");
    at += strlen(at);
    for (c = bare; *c; c++) {
        if (*c == '"') *at++ = '"';
        *at++ = *c;
    }
    if (hi) sprintf(at, "\" WHERE ROW_ID() BETWEEN %lu AND %lu AND NOT (", lo, hi);
    else strcpy(at, "\" WHERE NOT (");
    strcat(at, condition);
    strcat(at, "))");
    db_scope_enter(db, &scope, t->name);
    status = db_prepare(db, sql, &s);
    db_scope_leave(db, &scope);
    db_free(db, sql);
    if (status != DB_OK) return status;
    holds = 1;
    status = db_execute(s);
    if (status == DB_OK) status = db_next(s, &batch);
    if (status == DB_ROW) {
        holds = !batch->columns[0].valid[0] || batch->columns[0].integers[0];
        status = DB_OK;
    } else if (status == DB_DONE) status = DB_OK;
    db_finalize(s);
    if (status == DB_OK && !holds) {
        sprintf(message, "new row for relation \"%.63s\" violates check constraint \"%.63s\"", bare, check->name);
        status = db_violation(db, "23514", message, check->name, t, NULL, NULL);
    }
    return status;
}

db_status_t db_table_check_holds(db_t *db, const db_table_t *t, const db_check_t *check)
{
    return rows_hold(db, t, check, 0, 0);
}

/* After changes that only added rows to t, and changed nothing the
 * condition reads, the rows added are all that can make it false. */
static db_status_t added_rows_hold(db_t *db, size_t mark, const db_table_t *t, const db_check_t *check, int *done)
{
    db_change_t *entry;
    const db_row_slot_t *first, *last;
    size_t i;
    db_status_t status;
    *done = 0;
    for (i = mark; i < ds_vec_size(&db->journal); i++) {
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->table != t) continue;
        if (entry->kind != ST_INSERT || !entry->count || entry->first + entry->count > ds_vec_size(&t->rows))
            return DB_OK;
    }
    status = DB_OK;
    for (i = mark; status == DB_OK && i < ds_vec_size(&db->journal); i++) {
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->table != t) continue;
        first = db_slot((db_table_t *)t, entry->first);
        last = db_slot((db_table_t *)t, entry->first + entry->count - 1);
        status = first->stored && last->stored && first->id <= last->id ? rows_hold(db, t, check, first->id, last->id) :
                 rows_hold(db, t, check, 0, 0);
    }
    *done = 1;
    return status;
}

/* Whether the changes from journal entry mark on wrote t's rows. */
static int wrote(db_t *db, size_t mark, const db_table_t *t)
{
    db_change_t *entry;
    size_t i;
    for (i = mark; i < ds_vec_size(&db->journal); i++) {
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        if ((entry->kind == ST_INSERT || entry->kind == ST_UPDATE || entry->kind == ST_DELETE ||
             entry->kind == ST_TRUNCATE) && entry->table == t) return 1;
    }
    return 0;
}

/* The CHECKs with subqueries of tables a statement changed, or whose
 * conditions read a table it changed. */
static db_status_t check_tables(db_t *db, size_t mark, db_stmt_t *s)
{
    db_table_t *t;
    const db_check_t *check;
    size_t cursor, i;
    const void *key;
    void *value;
    db_status_t status;
    status = DB_OK;
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (t->view_text || !ds_vec_size(&t->checks)) continue;
        for (i = 0; status == DB_OK && i < ds_vec_size(&t->checks); i++) {
            check = (const db_check_t *)ds_vec_at(&t->checks, i);
            if (!db_check_enforced(check->text) || !db_check_subquery(check->text)) continue;
            if (changed(db, mark, s, check->text)) status = db_table_check_holds(db, t, check);
            else if (wrote(db, mark, t)) {
                int done;
                status = added_rows_hold(db, mark, t, check, &done);
                if (status == DB_OK && !done) status = db_table_check_holds(db, t, check);
            }
        }
    }
    return status;
}

/* DROP or RENAME of a table an assertion names (conservatively, by any
 * word of its text). */
db_status_t db_assertion_user(db_t *db, const char *table, const char **assertion)
{
    db_stmt_t *s;
    db_table_t *t;
    size_t cursor;
    const void *key;
    void *value;
    db_status_t status;
    *assertion = NULL;
    if (!db->has_assertions) return DB_OK;
    status = db_statement_new(db, &s);
    if (status != DB_OK) return status;
    /* A scan that ran out of memory reports that, not a mention. */
    db->allocation_error = DB_OK;
    cursor = 0;
    while (!*assertion && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (db_is_assertion(t) && db_text_mentions(s, t->view_text, table)) *assertion = t->name;
    }
    db_finalize(s);
    if (db->allocation_error != DB_OK) {
        *assertion = NULL;
        return db_alloc_error(db);
    }
    return DB_OK;
}

/* DROP or RENAME of a table another table's CHECK with a subquery names;
 * with self, RENAME, its own CHECKs too. */
db_status_t db_check_user(db_t *db, const char *table, int self, const char **check)
{
    db_stmt_t *s;
    db_table_t *t;
    const db_check_t *c;
    size_t cursor, i;
    const void *key;
    void *value;
    db_status_t status;
    *check = NULL;
    if (!db->has_assertions) return DB_OK;
    status = db_statement_new(db, &s);
    if (status != DB_OK) return status;
    db->allocation_error = DB_OK;
    cursor = 0;
    while (!*check && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (t->view_text || (!self && !strcmp(t->name, table))) continue;
        for (i = 0; !*check && i < ds_vec_size(&t->checks); i++) {
            c = (const db_check_t *)ds_vec_at(&t->checks, i);
            if (db_check_subquery(c->text) && db_text_mentions(s, c->text, db_bare_name(table))) *check = c->name;
        }
    }
    db_finalize(s);
    if (db->allocation_error != DB_OK) {
        *check = NULL;
        return db_alloc_error(db);
    }
    return DB_OK;
}
