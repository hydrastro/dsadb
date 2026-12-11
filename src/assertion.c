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
    int deferrable, deferred;
    if (db_assertion_parse(assertion->view_text, &deferrable, &deferred, &condition, &length) != DB_OK) return 0;
    return assertion->mode_serial == db->transaction_serial ? assertion->mode_deferred : deferred;
}

/* The condition as a query: false is a violation, unknown is not. */
db_status_t db_assertion_holds(db_t *db, const db_table_t *assertion)
{
    db_stmt_t *s;
    const db_batch_t *batch;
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
    db_finalize(s);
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
