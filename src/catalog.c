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

static db_status_t check_schema(db_t *db, db_table_t *table)
{
    size_t i, j, width;
    db_column_t *column, *other;
    width = ds_vec_size(&table->columns);
    if (!width || width > DB_MAX_COLUMNS || table->last_id > DB_ROW_ID_MAX ||
        (table->primary != DB_NONE && table->primary >= width))
        return db_fail(db, DB_CORRUPT, 0, "invalid table metadata");
    for (i = 0; i < width; i++) {
        column = (db_column_t *)ds_vec_at(&table->columns, i);
        if (!column->name || !*column->name || column->type < DB_INTEGER ||
            column->type > DB_TIMESTAMP || column->primary != (i == table->primary) ||
            (column->primary && (!column->not_null ||
             (column->type != DB_INTEGER && column->type != DB_BIGINT))))
            return db_fail(db, DB_CORRUPT, 0, "invalid column metadata");
        for (j = 0; j < i; j++) {
            other = (db_column_t *)ds_vec_at(&table->columns, j);
            if (!strcmp(other->name, column->name))
                return db_fail(db, DB_CORRUPT, 0, "duplicate column name");
        }
    }
    return DB_OK;
}

static db_status_t check_resident_rows(db_t *db, db_table_t *table)
{
    size_t i, j, holes, *position, count;
    unsigned long previous;
    db_row_slot_t *slot;
    db_column_t *column;
    db_value_t *cell;
    db_key_t key;
    count = ds_vec_size(&table->rows);
    holes = 0;
    previous = 0;
    for (i = 0; i < count; i++) {
        slot = db_slot(table, i);
        if (slot->id <= previous || slot->id > table->last_id)
            return db_fail(db, DB_CORRUPT, 0, "invalid row ID order or high-water mark");
        previous = slot->id;
        if (!slot->row) { holes++; continue; }
        for (j = 0; j < ds_vec_size(&table->columns); j++) {
            column = (db_column_t *)ds_vec_at(&table->columns, j);
            cell = &slot->row[j];
            if (cell->type != column->type && (cell->type != DB_NULL || column->not_null))
                return db_fail(db, DB_CORRUPT, 0, "stored value violates column definition");
        }
        if (table->primary == DB_NONE) continue;
        if (!db_primary_key(&slot->row[table->primary], &key))
            return db_fail(db, DB_CORRUPT, 0, "invalid primary key");
        position = (size_t *)ds_rh_map_get(&table->index, &key);
        if (!position || *position != i)
            return db_fail(db, DB_CORRUPT, 0, "primary key points to the wrong row");
    }
    if (holes != table->holes || ds_rh_map_size(&table->index) !=
        (table->primary == DB_NONE ? 0 : count - holes))
        return db_fail(db, DB_CORRUPT, 0, "row or primary-key index count mismatch");
    return DB_OK;
}

db_status_t db_integrity_check(db_t *db)
{
    const void *key;
    void *entry;
    size_t cursor;
    db_table_t *table;
    db_status_t status;
    if (!db) return DB_ERROR;
    db_clear_error(db);
    status = db_check_usable(db);
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        table = *(db_table_t **)entry;
        if (!table || table->detached || table->info || !table->name ||
            table->name != *(char *const *)key)
            return db_fail(db, DB_CORRUPT, 0, "invalid catalog reference");
        status = check_schema(db, table);
        if (status == DB_OK)
            status = table->disk ? db_disk_check(db, table) : check_resident_rows(db, table);
    }
    return status;
}

/* The table owns copies; on failure it keeps none of them. */
db_status_t db_set_checks(db_t *db, db_table_t *table, const db_check_t *checks, size_t count)
{
    db_check_t check;
    size_t i;
    for (i = 0; i < count; i++) {
        check.name = db_copy(db, checks[i].name, strlen(checks[i].name));
        check.text = db_copy(db, checks[i].text, strlen(checks[i].text));
        if (!check.name || !check.text || ds_vec_push(&table->checks, &check) != DS_OK) {
            db_free(db, check.name);
            db_free(db, check.text);
            db_destroy_checks(db, &table->checks);
            ds_vec_init(&table->checks, sizeof(db_check_t), &db->context);
            return db_alloc_error(db);
        }
    }
    return DB_OK;
}

void db_destroy_checks(db_t *db, ds_vec_t *checks)
{
    db_check_t *check;
    size_t i;
    for (i = 0; i < ds_vec_size(checks); i++) {
        check = (db_check_t *)ds_vec_at(checks, i);
        db_free(db, check->name);
        db_free(db, check->text);
    }
    ds_vec_destroy(checks);
}

int db_check_mentions(db_stmt_t *s, const db_table_t *table, const char *column)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&table->checks); i++)
        if (db_text_mentions(s, ((db_check_t *)ds_vec_at((ds_vec_t *)&table->checks, i))->text, column))
            return 1;
    return 0;
}
