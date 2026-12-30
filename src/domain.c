#include "internal.h"
#include <stdio.h>

/* Domains (SQL:2023 F251). A domain is a catalog entry like a view's: its
 * text holds the definition and its one column, value, has the domain's
 * type and default. A column of a domain names it; one without a DEFAULT
 * of its own borrows the default of the domain's entry (domain_default),
 * so a change of the domain needs only db_domain_refresh, which cannot
 * fail for want of memory and so also runs after undo. Writes check the
 * domain's constraints (db_domain_rules, db_domain_check). */

static db_column_t *domain_value(db_t *db, const char *name)
{
    db_table_t **found;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
    if (!found || !db_is_domain(*found) || ds_vec_size(&(*found)->columns) != 1) return NULL;
    return (db_column_t *)ds_vec_at(&(*found)->columns, 0);
}

long db_enum_position(const char *labels, const db_text_t *text)
{
    const char *at;
    size_t n;
    long position;
    if (!labels) return -1;
    for (at = labels, position = 0; *at; at += n + 1, position++) {
        n = strlen(at);
        if (n == text->size && !memcmp(at, text->data, n)) return position;
    }
    return -1;
}

/* The labels of an enumerated domain, read from its definition the first
 * time they are asked for. */
const char *db_enum_labels(db_t *db, const char *name)
{
    db_table_t **found, *t;
    db_stmt_t *scratch;
    db_domain_def_t def;
    db_error_t saved;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
    if (!found || !db_is_domain(*found)) return NULL;
    t = *found;
    if (t->enum_read) return t->enum_labels;
    if (!strstr(t->view_text, " ENUM (")) { t->enum_read = 1; return NULL; }
    saved = db->error;
    if (db_statement_new(db, &scratch) != DB_OK) { db->error = saved; return NULL; }
    memset(&def, 0, sizeof(def));
    if (db_domain_parse(scratch, t->name, t->view_text, &def) == DB_OK && def.labels) {
        size_t size;
        const char *at;
        for (at = def.labels; *at; at += strlen(at) + 1) {}
        size = (size_t)(at - def.labels) + 1;
        t->enum_labels = (char *)db_alloc(db, size);
        if (t->enum_labels) memcpy(t->enum_labels, def.labels, size);
    }
    db_finalize(scratch);
    db->error = saved;
    t->enum_read = t->enum_labels != NULL;
    return t->enum_labels;
}

int db_has_domain_columns(const db_table_t *t)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->columns); i++)
        if (((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i))->domain) return 1;
    return 0;
}

db_status_t db_domain_inherit(db_t *db, db_column_t *col)
{
    const db_column_t *value;
    if (!col->domain || (col->has_default && !col->domain_default)) return DB_OK;
    value = domain_value(db, col->domain);
    if (!value) return db_fail(db, DB_CORRUPT, 0, "unknown domain of a column");
    col->has_default = col->domain_default = value->has_default;
    col->clock_default = value->clock_default;
    col->default_value = value->default_value;
    return DB_OK;
}

db_status_t db_domain_refresh(db_t *db)
{
    size_t cursor, i;
    const void *key;
    void *entry;
    db_table_t *t;
    db_status_t status, first;
    first = DB_OK;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        t = *(db_table_t **)entry;
        for (i = 0; i < ds_vec_size(&t->columns); i++) {
            status = db_domain_inherit(db, (db_column_t *)ds_vec_at(&t->columns, i));
            if (status != DB_OK && first == DB_OK) first = status;
        }
    }
    return first;
}

int db_domain_used(db_t *db, const char *domain, const char **table, const char **column)
{
    size_t cursor, i;
    const void *key;
    void *entry;
    db_table_t *t;
    db_column_t *col;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *fields;
        t = *(db_table_t **)entry;
        /* A table's columns, and a composite type's fields. */
        fields = db_is_composite(t) ? db_composite_shape(db, t->name) : t;
        if (!fields || (fields == t && (t->view_text || t->sequence))) continue;
        for (i = 0; i < ds_vec_size(&fields->columns); i++) {
            col = (db_column_t *)ds_vec_at(&fields->columns, i);
            if (!col->domain || strcmp(col->domain, domain)) continue;
            *table = t->name;
            *column = col->name;
            return 1;
        }
    }
    return 0;
}

int db_sequence_used(db_t *db, const char *sequence, const char **table, const char **column)
{
    size_t cursor, i;
    const void *key;
    void *entry;
    db_table_t *t;
    db_column_t *col;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        t = *(db_table_t **)entry;
        if (t->view_text || t->sequence) continue;
        for (i = 0; i < ds_vec_size(&t->columns); i++) {
            col = (db_column_t *)ds_vec_at(&t->columns, i);
            if (!db_sequence_default(col) || strcmp(col->sequence, sequence)) continue;
            *table = t->name;
            *column = col->name;
            return 1;
        }
    }
    return 0;
}

/* A stored entry keeps only the value column's name and type code: the
 * type's parameters and the default come from the definition again. */
db_status_t db_domain_load(db_t *db, db_table_t *domain)
{
    db_stmt_t *stmt;
    db_domain_def_t *def;
    db_column_t *value;
    db_value_t copy;
    db_status_t status;
    value = (db_column_t *)ds_vec_at(&domain->columns, 0);
    status = db_statement_new(db, &stmt);
    if (status != DB_OK) return status;
    def = (db_domain_def_t *)db_arena_alloc(stmt, sizeof(*def));
    status = def ? db_domain_parse(stmt, domain->name, domain->view_text, def) : db_alloc_error(db);
    if (status == DB_OK && def->type.type != value->type) status = db_fail(db, DB_CORRUPT, 0, "invalid stored domain");
    db_value_clear(&copy);
    if (status == DB_OK && def->type.has_default && !def->type.clock_default)
        status = db_copy_cell(db, &def->type, &def->type.default_value, &copy);
    if (status == DB_OK) {
        db_value_release(db, &value->default_value);
        value->char_limit = def->type.char_limit;
        value->fixed_char = def->type.fixed_char;
        value->smallint = def->type.smallint;
        value->pg_type = def->type.pg_type;
        value->precision = def->type.precision;
        value->scale = def->type.scale;
        value->has_default = def->type.has_default;
        value->clock_default = def->type.clock_default;
        value->default_value = copy;
    }
    db_finalize(stmt);
    return status;
}

/* ALTER DOMAIN ... ADD CHECK or SET NOT NULL: the stored values of every
 * column of the domain must satisfy the new definition. */
db_status_t db_domain_validate(db_t *db, db_table_t *domain)
{
    db_stmt_t *rules;
    size_t cursor, i, pos;
    const void *key;
    void *entry;
    db_table_t *t;
    db_column_t *col;
    const db_value_t *row;
    db_row_holder_t held;
    db_status_t status;
    char message[200];
    memset(&held, 0, sizeof(held));
    status = db_domain_rules(db, domain, &rules);
    if (status != DB_OK) return status;
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        t = *(db_table_t **)entry;
        if (t->view_text || t->sequence) continue;
        for (i = 0; status == DB_OK && i < ds_vec_size(&t->columns); i++) {
            col = (db_column_t *)ds_vec_at(&t->columns, i);
            if (!col->domain || strcmp(col->domain, domain->name)) continue;
            for (pos = 0; status == DB_OK && pos < ds_vec_size(&t->rows); pos++) {
                if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
                row = db_row_peek(db, t, db_slot(t, pos), &held);
                if (!row) continue;
                status = db_domain_check(rules, &row[i]);
                if (status == DB_OK) status = db_row_fault_check(db);
                if (status == DB_CONSTRAINT && row[i].type == DB_NULL) status = db_null_rows(db, t, col->name, 1);
                else if (status == DB_CONSTRAINT) {
                    sprintf(message, "column \"%.63s\" of table \"%.63s\" contains values that violate the new "
                            "constraint", col->name, db_bare_name(t->name));
                    status = db_violation(db, "23514", message, NULL, t, col->name, NULL);
                }
            }
        }
    }
    db_row_holder_release(db, &held);
    db_finalize(rules);
    return status;
}
