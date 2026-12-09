#include "internal.h"

int db_schema_edit(db_kind_t kind)
{
    return kind == ST_DROP || kind == ST_RENAME_TABLE || kind == ST_RENAME_COLUMN;
}

/* DSA's Robin Hood map uses backshift deletion and retains capacity on
 * removal. Replacing a key, or restoring it during reverse undo, requires
 * no allocation. New names are allocated before the catalog is changed. */
static void rename_table(db_t *db, db_table_t *table, char *name)
{
    ds_rh_map_remove(&db->catalog, &table->name, NULL);
    table->name = name;
    ds_rh_map_insert(&db->catalog, &table->name, &table);
}

db_status_t db_edit_schema(db_t *db, db_change_t *change, const char *name,
                           const char *column, const char *replacement)
{
    db_table_t **found, *table;
    db_column_t *col, *target;
    size_t i;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
    if (!found) return db_fail(db, DB_NOT_FOUND, 0, "unknown table");
    change->table = table = *found;
    change->name = table->name;
    if (change->kind == ST_DROP) {
        ds_rh_map_remove(&db->catalog, &table->name, NULL);
        table->detached = 1;
        table->plan_refs++; /* A pending drop owns a reference until commit or undo. */
        return DB_OK;
    }
    target = NULL;
    if (change->kind == ST_RENAME_TABLE) {
        if (ds_rh_map_contains(&db->catalog, &replacement))
            return db_fail(db, DB_CONSTRAINT, 0, "table name already exists");
    } else {
        for (i = 0; i < ds_vec_size(&table->columns); i++) {
            col = (db_column_t *)ds_vec_at(&table->columns, i);
            if (!strcmp(col->name, replacement))
                return db_fail(db, DB_CONSTRAINT, 0, "column name already exists");
            if (!strcmp(col->name, column)) { target = col; change->first = i; }
        }
        if (!target) return db_fail(db, DB_NOT_FOUND, 0, "unknown column");
    }
    change->new_name = db_copy(db, replacement, strlen(replacement));
    if (!change->new_name) return db_alloc_error(db);
    if (target) {
        change->old_name = target->name;
        target->name = change->new_name;
    } else {
        change->old_name = table->name;
        rename_table(db, table, change->new_name);
    }
    return DB_OK;
}

void db_undo_schema(db_t *db, db_change_t *change)
{
    db_table_t *table;
    db_column_t *column;
    table = change->table;
    if (change->kind == ST_DROP) {
        ds_rh_map_insert(&db->catalog, &table->name, &table);
        table->detached = 0;
    } else if (change->kind == ST_RENAME_TABLE) rename_table(db, table, change->old_name);
    else {
        column = (db_column_t *)ds_vec_at(&table->columns, change->first);
        column->name = change->old_name;
    }
}

db_status_t db_truncate_table(db_t *db, db_change_t *change)
{
    db_table_contents_t *old;
    ds_rh_map_config_t config;
    ds_rh_map_t index;
    db_table_t *t;
    t = change->table;
    old = (db_table_contents_t *)db_alloc(db, sizeof(*old));
    if (!old) return db_alloc_error(db);
    db_key_config(db, &config);
    if (ds_rh_map_init(&index, &config, 0) != DS_OK) {
        db_free(db, old);
        return db_alloc_error(db);
    }
    old->rows = t->rows;
    old->index = t->index;
    old->last_id = t->last_id;
    old->holes = t->holes;
    ds_vec_init(&t->rows, sizeof(db_row_slot_t), &db->context);
    t->index = index;
    t->holes = 0;
    if (change->restart_identity) t->last_id = 0;
    change->retired = old;
    return DB_OK;
}

void db_finish_truncate(db_t *db, db_change_t *change, int commit)
{
    db_table_contents_t *old;
    db_table_t *t;
    db_row_slot_t *slot;
    size_t i;
    old = change->retired;
    t = change->table;
    if (commit) {
        for (i = 0; i < ds_vec_size(&old->rows); i++) {
            slot = (db_row_slot_t *)ds_vec_at(&old->rows, i);
            db_row_destroy(db, slot->row, ds_vec_size(&t->columns));
        }
        ds_vec_destroy(&old->rows);
        ds_rh_map_destroy(&old->index);
    } else {
        /* Later inserts have been undone before this journal entry. */
        ds_vec_destroy(&t->rows);
        ds_rh_map_destroy(&t->index);
        t->rows = old->rows;
        t->index = old->index;
        t->last_id = old->last_id;
        t->holes = old->holes;
    }
    db_free(db, old);
}
