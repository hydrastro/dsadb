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
    db_note_name(db, name);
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
        if (db_referenced_by_other(db, table))
            return db_fail(db, DB_CONSTRAINT, 0, "table is referenced by a foreign key of another table");
        ds_rh_map_remove(&db->catalog, &table->name, NULL);
        db_note_name(db, table->name);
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
        db_note_name(db, table->name);
        table->detached = 0;
        if (db_is_trigger(table)) db->has_triggers = 1;
    } else if (change->kind == ST_RENAME_TABLE) rename_table(db, table, change->old_name);
    else if (change->first == DB_NONE) db_undo_constraint_rename(db, change);
    else {
        column = (db_column_t *)ds_vec_at(&table->columns, change->first);
        column->name = change->old_name;
    }
}

db_status_t db_truncate_table(db_t *db, db_change_t *change)
{
    db_table_contents_t *old;
    db_keymap_t index;
    db_table_t *t;
    t = change->table;
    if (db_referenced_by_other(db, t))
        return db_fail(db, DB_CONSTRAINT, 0, "cannot truncate a table referenced by a foreign key");
    /* RESTART IDENTITY also restarts the identity column, transactionally. */
    if (change->restart_identity && t->identity && !change->saved) {
        db_sequence_settle(db, t);
        change->saved = db_sequence_copy(db, t->identity);
        if (!change->saved) return db_alloc_error(db);
    }
    old = (db_table_contents_t *)db_alloc(db, sizeof(*old));
    if (!old) goto failed;
    if (db_keymap_init(&index, db) != DS_OK) {
        db_free(db, old);
        goto failed;
    }
    if (db_unique_swap_empty(db, t, &old->unique_maps) != DB_OK) {
        db_keymap_destroy(&index);
        db_free(db, old);
        goto failed;
    }
    old->unique_count = ds_vec_size(&t->uniques);
    old->index_count = ds_vec_size(&t->indexes);
    if (db_index_swap_empty(db, t, &old->index_chains) != DB_OK) {
        db_unique_restore(db, t, old->unique_maps, old->unique_count, 0);
        db_keymap_destroy(&index);
        db_free(db, old);
        goto failed;
    }
    old->rows = t->rows;
    old->index = t->index;
    old->last_id = t->last_id;
    old->holes = t->holes;
    db_key_order_drop(db, t);
    ds_vec_init(&t->rows, sizeof(db_row_slot_t), &db->context);
    t->index = index;
    t->holes = 0;
    /* The new rows are numbered from 0, as the store numbers them. */
    old->store_slots = t->store_slots;
    t->store_slots = NULL;
    if (change->restart_identity) t->last_id = 0;
    if (change->restart_identity && t->identity) {
        t->identity->current = t->identity->start;
        t->identity->called = 0;
        t->identity->has_reserved = 0;
        db_sequence_range_drop(db, t);
    }
    change->retired = old;
    return DB_OK;
failed:
    db_free(db, change->saved);
    change->saved = NULL;
    return db_alloc_error(db);
}

void db_finish_truncate(db_t *db, db_change_t *change, int commit)
{
    db_table_contents_t *old;
    db_table_t *t;
    db_row_slot_t *slot;
    size_t i;
    old = change->retired;
    t = change->table;
    db_key_order_drop(db, t);
    if (commit) {
        /* Before the maps go: an evicted row's kept strings are its own. */
        for (i = 0; i < ds_vec_size(&old->rows); i++) {
            slot = (db_row_slot_t *)ds_vec_at(&old->rows, i);
            db_row_drop(db, t, slot->stored);
        }
        ds_vec_destroy(&old->rows);
        db_keymap_destroy(&old->index);
        db_unique_restore(db, t, old->unique_maps, old->unique_count, 1);
        db_index_restore(db, t, old->index_chains, old->index_count, 1);
    } else {
        db_unique_restore(db, t, old->unique_maps, old->unique_count, 0);
        db_index_restore(db, t, old->index_chains, old->index_count, 0);
        /* Later inserts have been undone before this journal entry. */
        ds_vec_destroy(&t->rows);
        db_keymap_destroy(&t->index);
        t->rows = old->rows;
        t->index = old->index;
        t->last_id = old->last_id;
        t->holes = old->holes;
        t->store_slots = old->store_slots;
        if (change->saved && t->identity) {
            *t->identity = *change->saved;
            db_sequence_range_drop(db, t);
        }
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
        if (!column->name || !*column->name || !db_valid_column_type(column->type) ||
            column->primary != (i == table->primary) ||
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
    const db_value_t *cell, *row;
    db_row_holder_t held;
    db_key_t key;
    memset(&held, 0, sizeof(held));
    count = ds_vec_size(&table->rows);
    holes = 0;
    previous = 0;
    for (i = 0; i < count; i++) {
        slot = db_slot(table, i);
        if (slot->id <= previous || slot->id > table->last_id)
            return db_fail(db, DB_CORRUPT, 0, "invalid row ID order or high-water mark");
        previous = slot->id;
        if (!slot->stored) { holes++; continue; }
        row = db_row_peek(db, table, slot, &held);
        for (j = 0; j < ds_vec_size(&table->columns); j++) {
            column = (db_column_t *)ds_vec_at(&table->columns, j);
            cell = &row[j];
            if (cell->type != column->type && (cell->type != DB_NULL || column->not_null))
                return db_fail(db, DB_CORRUPT, 0, "stored value violates column definition");
        }
        if (table->primary == DB_NONE) continue;
        if (!db_primary_key(&row[table->primary], &key))
            return db_fail(db, DB_CORRUPT, 0, "invalid primary key");
        position = db_keymap_get(&table->index, &key);
        if (!position || *position != i)
            return db_fail(db, DB_CORRUPT, 0, "primary key points to the wrong row");
    }
    db_row_holder_release(db, &held);
    if (db->row_fault != DB_OK) return db_row_fault_check(db);
    if (holes != table->holes || db_keymap_size(&table->index) !=
        (table->primary == DB_NONE ? 0 : count - holes))
        return db_fail(db, DB_CORRUPT, 0, "row or primary-key index count mismatch");
    return db_key_order_check(db, table);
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
    if (status == DB_OK) status = db_isnap_verify(db);
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        table = *(db_table_t **)entry;
        if (!table || table->detached || table->info || !table->name ||
            table->name != *(char *const *)key)
            return db_fail(db, DB_CORRUPT, 0, "invalid catalog reference");
        /* A sequence is a catalog entry with a generator and no columns. */
        if (table->sequence) {
            if (ds_vec_size(&table->columns) || ds_vec_size(&table->rows) ||
                !db_sequence_valid(db, table->sequence))
                return db_fail(db, DB_CORRUPT, 0, "invalid sequence state");
            continue;
        }
        if (table->identity && (table->identity_column >= ds_vec_size(&table->columns) ||
                                !db_sequence_valid(db, table->identity)))
            return db_fail(db, DB_CORRUPT, 0, "invalid identity state");
        status = check_schema(db, table);
        if (status == DB_OK)
            status = table->disk ? db_disk_check(db, table) : check_resident_rows(db, table);
        if (status == DB_OK) status = db_check_references(db, table);
        if (status == DB_OK && !table->disk) status = db_index_check(db, table);
        if (status == DB_OK && !table->disk) status = db_unique_verify(db, table);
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
        check.separate_wal = 0;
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

int db_column_edit(db_kind_t kind)
{
    return kind == ST_ADD_COLUMN || kind == ST_DROP_COLUMN || kind == ST_ALTER_COLUMN;
}

static void free_rows(db_t *db, ds_vec_t *rows, size_t cell, int containers_only)
{
    db_row_slot_t *slot;
    size_t i;
    for (i = 0; i < ds_vec_size(rows); i++) {
        slot = (db_row_slot_t *)ds_vec_at(rows, i);
        if (!slot->stored) continue;
        if (!containers_only) db_value_release(db, &slot->stored[cell]);
        db_free(db, slot->stored);
    }
    ds_vec_destroy(rows);
}

/* Build the new columns and rows before touching the table, so a failure
 * leaves it unchanged. ADD fills the new cell with an owned default. */
static db_status_t rebuild(db_t *db, db_table_t *t, db_column_change_t *c, int add,
                           const db_value_t *fill)
{
    ds_vec_t columns, rows;
    db_column_t *col;
    db_row_slot_t slot, *old;
    size_t i, j, width, cell;
    db_status_t status;
    width = ds_vec_size(&t->columns);
    cell = c->index;
    ds_vec_init(&columns, sizeof(db_column_t), &db->context);
    ds_vec_init(&rows, sizeof(db_row_slot_t), &db->context);
    if (ds_vec_reserve(&columns, add ? width + 1 : width - 1) != DS_OK ||
        ds_vec_reserve(&rows, ds_vec_size(&t->rows)) != DS_OK) goto nomem;
    for (i = 0; i < width; i++) {
        if (!add && i == cell) continue;
        ds_vec_push(&columns, ds_vec_at(&t->columns, i));
    }
    if (add) ds_vec_push(&columns, &c->column);
    for (i = 0; i < ds_vec_size(&t->rows); i++) {
        old = (db_row_slot_t *)ds_vec_at(&t->rows, i);
        slot.id = old->id;
        slot.stored = NULL;
        if (old->stored) {
            db_value_t *was;
            /* The versions share cells: an evicted row comes back first. */
            if (db_row_load(db, t, old, &was) != DB_OK) {
                status = db->error.code;
                free_rows(db, &rows, add ? width : 0, !add);
                ds_vec_destroy(&columns);
                return status;
            }
            slot.stored = (db_value_t *)db_calloc(db, add ? width + 1 : width - 1, sizeof(db_value_t));
            if (!slot.stored) goto nomem;
            for (j = 0; j < width; j++) {
                if (!add && j == cell) continue;
                slot.stored[add || j < cell ? j : j - 1] = was[j];
            }
            if (add) {
                db_value_t fresh;
                char uuid[37];
                col = (db_column_t *)ds_vec_back(&columns);
                fresh = *fill;
                status = DB_OK;
                if (db_uuid_default(col) || db_uuid_time_default(col)) {
                    /* DEFAULT GEN_RANDOM_UUID(): a UUID of its own per row. */
                    if (db_uuid_default(col)) db_uuid_format(db, uuid);
                    else status = db_uuid_v1_format(db, uuid);
                    fresh.type = DB_TEXT;
                    fresh.u.basic.text.data = uuid;
                    fresh.u.basic.text.size = 36;
                }
                if (status == DB_OK) status = db_copy_cell(db, col, &fresh, &slot.stored[width]);
                if (status != DB_OK) {
                    db_free(db, slot.stored);
                    free_rows(db, &rows, width, 0);
                    ds_vec_destroy(&columns);
                    return status;
                }
            }
        }
        ds_vec_push(&rows, &slot);
    }
    c->columns = t->columns;
    c->rows = t->rows;
    c->primary = t->primary;
    c->rebuilt = 1;
    t->columns = columns;
    t->rows = rows;
    if (!add && t->primary != DB_NONE && t->primary > cell) t->primary--;
    return DB_OK;
nomem:
    free_rows(db, &rows, add ? width : 0, !add);
    ds_vec_destroy(&columns);
    return db_alloc_error(db);
}

/* ALTER COLUMN ... SET DATA TYPE: new rows whose cell holds the converted
 * value, built before the table changes. A column that keys a constraint
 * or an index, that an expression stores or that a generated column (an
 * expression index's too) reads, keeps its type, as in PostgreSQL: the
 * stored cells follow their inputs. CHECK constraints compile for the new
 * type and must hold for every row. */
static db_status_t change_type(db_t *db, db_table_t *t, db_column_change_t *c, const db_column_t *definition)
{
    ds_vec_t columns, rows;
    db_column_t *col, next;
    db_row_slot_t slot, *old;
    db_stmt_t *scratch, *rules;
    size_t i, j, width, cell;
    db_status_t status;
    width = ds_vec_size(&t->columns);
    cell = c->index;
    col = (db_column_t *)ds_vec_at(&t->columns, cell);
    if (definition->domain) return db_fail(db, DB_TYPE, 0, "SET DATA TYPE takes a data type, not a domain");
    if (col->domain) return db_fail(db, DB_CONSTRAINT, 0, "the column's type is its domain's");
    if (col->primary || t->primary == cell) return db_fail(db, DB_CONSTRAINT, 0, "cannot change the type of a primary key column");
    if (db_unique_uses(t, cell)) return db_fail(db, DB_CONSTRAINT, 0, "column is used by a UNIQUE constraint");
    if (db_index_uses(t, cell)) return db_fail(db, DB_CONSTRAINT, 0, "column is used by an index");
    if (t->identity && t->identity_column == cell)
        return db_fail(db, DB_CONSTRAINT, 0, "cannot change the type of an identity column");
    if (db_is_generated(t, cell)) return db_fail(db, DB_CONSTRAINT, 0, "cannot change the type of a generated column");
    if (t->period_name && (cell == t->period_start || cell == t->period_end))
        return db_fail(db, DB_CONSTRAINT, 0, "column is used by a period");
    if (db_column_referenced(db, t, cell))
        return db_fail(db, DB_CONSTRAINT, 0, "column is used by a FOREIGN KEY constraint");
    if (col->clock_default == 1 && db_zoneless(definition->type) != db_zoneless(col->type))
        return db_fail(db, DB_TYPE, 0, "current time default must match column type");
    if (db_sequence_default(col) && !db_is_numeric(definition->type))
        return db_fail(db, DB_TYPE, 0, "a sequence default needs a numeric column");
    if (db_expression_default(col)) {
        /* The expression stays: its value must convert to the new type. */
        db_column_t probe;
        probe = *col;
        probe.type = definition->type;
        probe.char_limit = definition->char_limit;
        probe.fixed_char = definition->fixed_char;
        probe.precision = definition->precision;
        probe.scale = definition->scale;
        probe.smallint = definition->smallint;
        probe.pg_type = definition->pg_type;
        probe.cardinality = definition->cardinality;
        status = db_default_check(db, &probe);
        if (status != DB_OK) return status;
    }
    next = *col;
    next.type = definition->type;
    next.char_limit = definition->char_limit;
    next.fixed_char = definition->fixed_char;
    next.precision = definition->precision;
    next.scale = definition->scale;
    next.smallint = definition->smallint;
    next.pg_type = definition->pg_type;
    next.cardinality = definition->cardinality;
    /* The new type's collation: the one given, else the default. */
    next.collation = db_base_type(definition->type) == DB_TEXT ? definition->collation : 0;
    db_value_clear(&next.default_value);
    status = db_statement_new(db, &scratch);
    if (status != DB_OK) return status;
    i = (size_t)db_generated_mentions(scratch, t, col->name);
    if (i) {
        db_finalize(scratch);
        return db_fail(db, DB_CONSTRAINT, 0, i == 2 ? "column is used by an index on an expression" :
                       "column is used by a generated column");
    }
    status = db_convert_allowed(scratch, (int)col->type, &next);
    if (status != DB_OK) { db_finalize(scratch); return status; }
    if (col->has_default && !col->clock_default) {
        status = db_convert_value(scratch, &next, &col->default_value, &next.default_value);
        if (status != DB_OK) { db_finalize(scratch); return status; }
    } else next.default_value = col->default_value;
    ds_vec_init(&columns, sizeof(db_column_t), &db->context);
    ds_vec_init(&rows, sizeof(db_row_slot_t), &db->context);
    if (ds_vec_reserve(&columns, width) != DS_OK || ds_vec_reserve(&rows, ds_vec_size(&t->rows)) != DS_OK)
        status = db_alloc_error(db);
    for (i = 0; status == DB_OK && i < width; i++)
        ds_vec_push(&columns, i == cell ? &next : ds_vec_at(&t->columns, i));
    for (i = 0; status == DB_OK && i < ds_vec_size(&t->rows); i++) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        old = (db_row_slot_t *)ds_vec_at(&t->rows, i);
        slot.id = old->id;
        slot.stored = NULL;
        if (old->stored) {
            db_value_t *was;
            /* The versions share cells: an evicted row comes back first. */
            status = db_row_load(db, t, old, &was);
            if (status != DB_OK) break;
            slot.stored = (db_value_t *)db_calloc(db, width, sizeof(db_value_t));
            if (!slot.stored) { status = db_alloc_error(db); break; }
            for (j = 0; j < width; j++) if (j != cell) slot.stored[j] = was[j];
            status = db_convert_value(scratch, &next, &was[cell], &slot.stored[cell]);
            if (status != DB_OK) { db_free(db, slot.stored); break; }
        }
        ds_vec_push(&rows, &slot);
    }
    db_finalize(scratch);
    if (status != DB_OK) {
        free_rows(db, &rows, cell, 0);
        ds_vec_destroy(&columns);
        if (col->has_default && !col->clock_default) db_value_release(db, &next.default_value);
        return status;
    }
    c->column = *col;
    c->columns = t->columns;
    c->rows = t->rows;
    c->primary = t->primary;
    c->rebuilt = 1;
    t->columns = columns;
    t->rows = rows;
    t->version = ++db->layout_epoch;
    rules = NULL;
    status = db_rules_statement(db, t, &rules);
    for (i = 0; status == DB_OK && i < ds_vec_size(&t->rows); i++) {
        db_value_t *row;
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        row = db_slot(t, i)->stored;
        if (row) status = db_check_row(rules, row);
    }
    db_finalize(rules);
    if (status != DB_OK) {
        /* Back to the old version; the new rows own only the new cells. */
        columns = t->columns; rows = t->rows;
        t->columns = c->columns; t->rows = c->rows;
        free_rows(db, &rows, cell, 0);
        if (col->has_default && !col->clock_default)
            db_value_release(db, &((db_column_t *)ds_vec_at(&columns, cell))->default_value);
        ds_vec_destroy(&columns);
        c->rebuilt = 0;
        t->version = ++db->layout_epoch;
        return status;
    }
    return DB_OK;
}

/* ALTER COLUMN ... DROP EXPRESSION: a generated column becomes an ordinary
 * one that keeps its stored values. */
static db_status_t drop_expression(db_t *db, db_table_t *t, db_column_change_t *c)
{
    db_generated_t *g;
    size_t i;
    for (i = 0; i < ds_vec_size(&t->generated); i++) {
        g = (db_generated_t *)ds_vec_at(&t->generated, i);
        if (g->column != c->index) continue;
        if (!strcmp(g->text, "ROW START") || !strcmp(g->text, "ROW END"))
            return db_fail(db, DB_CONSTRAINT, 0, "a system-time period column stays generated");
        c->column = *(db_column_t *)ds_vec_at(&t->columns, c->index);
        c->generated = *g;
        c->generated_at = i;
        ds_vec_erase(&t->generated, i, NULL);
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    return db_fail(db, DB_CONSTRAINT, 0, "column is not a generated column");
}

/* ADD COLUMN ... GENERATED ALWAYS AS (text), after db_alter_columns added
 * the column with NULL cells: the expression joins the table's, and each
 * existing row's cell is computed. Undo removes both with the column. */
db_status_t db_add_generated(db_t *db, db_change_t *change, const char *text)
{
    db_table_t *t;
    db_column_change_t *c;
    db_generated_t stored;
    db_stmt_t *rules;
    db_value_t *row;
    db_status_t status;
    size_t i;
    t = change->table;
    c = change->shape;
    if (!t || !c || change->kind != ST_ADD_COLUMN) return db_fail(db, DB_ERROR, 0, "no column was added");
    if (ds_vec_size(&t->generated) == DB_MAX_COLUMNS) return db_fail(db, DB_LIMIT, 0, "too many generated columns");
    stored.column = c->index;
    stored.text = db_copy(db, text, strlen(text));
    if (!stored.text || ds_vec_push(&t->generated, &stored) != DS_OK) {
        db_free(db, stored.text);
        return db_alloc_error(db);
    }
    c->action = 7;
    c->generated_at = ds_vec_size(&t->generated) - 1;
    c->generated_text = stored.text;
    t->version = ++db->layout_epoch;
    rules = NULL;
    status = db_rules_statement(db, t, &rules);
    for (i = 0; status == DB_OK && i < ds_vec_size(&t->rows); i++) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        row = db_slot(t, i)->stored;
        if (row) status = db_generate_column(rules, row, c->index);
    }
    if (rules) db_finalize(rules);
    return status;
}

/* A new table has no resident rows to invalidate. Before its first write,
 * an expression index may append its hidden generated column. Allow more
 * such indexes, but not an arbitrary sequence of layout or row edits. */
static int new_empty_expression_index(db_t *db, const db_table_t *t, const db_change_t *change,
                                      const db_column_t *definition)
{
    const db_change_t *e;
    const db_column_change_t *shape;
    size_t i;
    int created;
    if (!definition || change->kind != ST_ADD_COLUMN || !db->internal_auth ||
        strncmp(definition->name, ".ix", 3) || ds_vec_size(&t->rows)) return 0;
    created = 0;
    for (i = 0; i < ds_vec_size(&db->journal); ++i) {
        e = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (e == change || e->table != t) continue;
        if (e->kind == ST_CREATE && !e->count && !e->full_table_image) created = 1;
        else if (e->kind == ST_ADD_COLUMN && (shape = e->shape) != NULL && shape->action == 7 &&
                 !strncmp(shape->column.name, ".ix", 3)) continue;
        else if (e->kind == ST_ADD_CONSTRAINT && (e->constraint == DB_CONSTRAINT_INDEX ||
                 (e->constraint == DB_CONSTRAINT_UNIQUE && ds_vec_size((ds_vec_t *)&e->items) &&
                  (*(db_unique_t **)ds_vec_at((ds_vec_t *)&e->items, 0))->index))) continue;
        else return 0;
    }
    return created;
}

/* Whether a column change may follow the transaction's other changes to
 * its table. Each column change's record says what it did, as the change
 * left its column, and a table the transaction created is written as it
 * ends, its column changes in it (snapshot.c). What may not come before
 * is a change of rows, whose records hold rows of the layout they had,
 * and before DROP COLUMN of a table that was there, an added constraint
 * or index, whose record names columns by place. */
static int column_change_allowed(db_t *db, const db_table_t *t, const db_change_t *change)
{
    const db_change_t *other;
    size_t i;
    int created;
    created = 0;
    for (i = 0; i < ds_vec_size(&db->journal); i++) {
        other = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (other != change && other->table == t && other->kind == ST_CREATE) created = 1;
    }
    for (i = 0; i < ds_vec_size(&db->journal); i++) {
        other = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (other == change || other->table != t) continue;
        switch (other->kind) {
        case ST_CREATE: case ST_DROP_CONSTRAINT: case ST_ADD_COLUMN: case ST_DROP_COLUMN: case ST_ALTER_COLUMN:
        case ST_RENAME_COLUMN:
            continue;
        case ST_ADD_CONSTRAINT:
            if (change->kind == ST_DROP_COLUMN && !created) return 0;
            continue;
        default:
            return 0;
        }
    }
    return 1;
}

/* ADD COLUMN, DROP COLUMN and ALTER COLUMN, after no change of the table's
 * rows in the current transaction (column_change_allowed). Statements
 * prepared earlier must be prepared again: the table's layout version
 * changes. */
db_status_t db_alter_columns(db_t *db, db_change_t *change, const char *name, const char *column_name,
                             const db_column_t *definition, int action, const db_value_t *clock_fill)
{
    db_table_t **found, *t;
    db_column_t *col;
    db_column_change_t *c;
    db_value_t fill;
    db_status_t status;
    size_t i, width;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
    if (!found) return db_fail(db, DB_NOT_FOUND, 0, "unknown table");
    t = *found;
    if (db_is_function(t)) return db_fail(db, DB_TYPE, 0, "a function is not a table");
    if (db_is_trigger(t)) return db_fail(db, DB_TYPE, 0, "a trigger is not a table");
    if (db_is_domain(t)) return db_fail(db, DB_TYPE, 0, "a domain is not a table");
    if (db_is_assertion(t)) return db_fail(db, DB_TYPE, 0, "an assertion is not a table");
    if (t->view_text) return db_fail(db, DB_CONSTRAINT, 0, "views cannot be altered or truncated");
    if (t->disk) return db_fail(db, DB_STATE, 0, "paged database is read-only");
    /* SET and DROP DEFAULT and NOT NULL change the column, not its rows'
     * layout: after the table's rows in a transaction too, as migrations
     * do (fill a column, then make it NOT NULL). */
    if (!(change->kind == ST_ALTER_COLUMN && action >= 1 && action <= 4) &&
        !new_empty_expression_index(db, t, change, definition) && !column_change_allowed(db, t, change))
        return db_fail(db, DB_STATE, 0, "alter a table's columns before its rows in a transaction");
    width = ds_vec_size(&t->columns);
    col = NULL;
    for (i = 0; i < width; i++) {
        db_column_t *candidate;
        candidate = (db_column_t *)ds_vec_at(&t->columns, i);
        if (!strcmp(candidate->name, change->kind == ST_ADD_COLUMN ? definition->name : column_name)) {
            col = candidate;
            break;
        }
    }
    if (change->kind == ST_ADD_COLUMN ? col != NULL : col == NULL)
        return db_fail(db, change->kind == ST_ADD_COLUMN ? DB_CONSTRAINT : DB_NOT_FOUND, 0,
                       change->kind == ST_ADD_COLUMN ? "column name already exists" : "unknown column");
    c = (db_column_change_t *)db_calloc(db, 1, sizeof(*c));
    if (!c) return db_alloc_error(db);
    c->index = i;
    c->action = action;
    change->table = t;
    change->name = t->name;
    change->first = i;
    if (change->kind == ST_ADD_COLUMN) {
        if (width == DB_MAX_COLUMNS) { db_free(db, c); return db_fail(db, DB_LIMIT, 0, "column limit exceeded"); }
        c->column = *definition;
        db_value_clear(&c->column.default_value);
        c->column.domain = c->column.sequence = NULL;
        c->column.name = db_copy(db, definition->name, strlen(definition->name));
        status = c->column.name ? DB_OK : db_alloc_error(db);
        if (status == DB_OK && db_sequence_default(definition)) {
            /* Each existing row would draw a number the log cannot replay. */
            if (ds_vec_size(&t->rows) != t->holes)
                status = db_fail(db, DB_CONSTRAINT, 0, "a sequence default cannot fill existing rows: "
                                 "add the column, fill it with UPDATE, then SET DEFAULT");
            else if (!db_is_numeric(definition->type))
                status = db_fail(db, DB_TYPE, 0, "a sequence default needs a numeric column");
            else {
                c->column.sequence = db_copy(db, definition->sequence, strlen(definition->sequence));
                if (!c->column.sequence) status = db_alloc_error(db);
            }
        } else if (status == DB_OK && db_expression_default(definition)) {
            c->column.sequence = db_copy(db, definition->sequence, strlen(definition->sequence));
            if (!c->column.sequence) status = db_alloc_error(db);
        }
        if (status == DB_OK && definition->domain) {
            c->column.domain = db_copy(db, definition->domain, strlen(definition->domain));
            /* A domain's default is borrowed from the domain's entry. */
            if (!c->column.domain) status = db_alloc_error(db);
            else status = db_domain_inherit(db, &c->column);
        }
        if (status == DB_OK && definition->has_default && !definition->clock_default && !definition->domain_default)
            status = db_copy_cell(db, &c->column, &definition->default_value, &c->column.default_value);
        db_value_clear(&fill);
        if (definition->clock_default && clock_fill) fill = c->fill = *clock_fill;
        else if (definition->has_default) fill = c->column.default_value;
        if (status == DB_OK && fill.type == DB_NULL && definition->not_null &&
            ds_vec_size(&t->rows) != t->holes)
            status = db_null_rows(db, t, c->column.name, 0);
        if (status == DB_OK) status = rebuild(db, t, c, 1, &fill);
        if (status != DB_OK) {
            db_free(db, c->column.name);
            db_free(db, c->column.domain);
            db_free(db, c->column.sequence);
            if (!c->column.domain_default) db_value_release(db, &c->column.default_value);
            db_free(db, c);
            return status;
        }
    } else if (change->kind == ST_DROP_COLUMN) {
        status = DB_OK;
        if (width == 1) status = db_fail(db, DB_CONSTRAINT, 0, "a table needs at least one column");
        else if (col->primary) status = db_fail(db, DB_CONSTRAINT, 0, "cannot drop the primary key column");
        else if (db_unique_uses(t, i)) status = db_fail(db, DB_CONSTRAINT, 0, "column is used by a UNIQUE constraint");
        else if (db_index_uses(t, i)) status = db_fail(db, DB_CONSTRAINT, 0, "column is used by an index");
        else if (t->identity && t->identity_column == i)
            status = db_fail(db, DB_CONSTRAINT, 0, "cannot drop an identity column");
        else if (t->period_name && (i == t->period_start || i == t->period_end))
            status = db_fail(db, DB_CONSTRAINT, 0, "column is used by a period");
        else if (db_column_referenced(db, t, i))
            status = db_fail(db, DB_CONSTRAINT, 0, "column is used by a FOREIGN KEY constraint");
        if (status == DB_OK) {
            size_t g;
            c->column = *col;
            /* A generated column's expression goes with it, kept for undo. */
            for (g = 0; g < ds_vec_size(&t->generated); g++) {
                db_generated_t *gen;
                gen = (db_generated_t *)ds_vec_at(&t->generated, g);
                if (gen->column != c->index) continue;
                if (!strcmp(gen->text, "ROW START") || !strcmp(gen->text, "ROW END")) {
                    status = db_fail(db, DB_CONSTRAINT, 0, "cannot drop a system-time period column");
                    break;
                }
                c->generated = *gen;
                c->generated_at = g;
                c->action = 8;
                ds_vec_erase(&t->generated, g, NULL);
                break;
            }
            if (status == DB_OK) status = rebuild(db, t, c, 0, NULL);
            if (status != DB_OK && c->action == 8) {
                (void)ds_vec_insert(&t->generated, c->generated_at, &c->generated);
                c->action = 0;
            }
            if (status == DB_OK) db_unique_shift(t, c->index, -1);
            if (status == DB_OK) db_index_shift(t, c->index, -1);
            if (status == DB_OK) db_foreign_key_shift(db, t, c->index, -1);
            if (status == DB_OK && t->identity && t->identity_column > c->index) t->identity_column--;
            if (status == DB_OK && t->period_name) {
                if (t->period_start > c->index) t->period_start--;
                if (t->period_end > c->index) t->period_end--;
            }
            for (g = 0; status == DB_OK && g < ds_vec_size(&t->generated); g++)
                if (((db_generated_t *)ds_vec_at(&t->generated, g))->column > c->index)
                    ((db_generated_t *)ds_vec_at(&t->generated, g))->column--;
        }
        if (status != DB_OK) { db_free(db, c); return status; }
    } else if (action == 5 || action == 6) {
        status = action == 5 ? change_type(db, t, c, definition) : drop_expression(db, t, c);
        if (status != DB_OK) { db_free(db, c); return status; }
        c->after = *(db_column_t *)ds_vec_at(&t->columns, c->index);
        c->has_after = 1;
        change->shape = c;
        return DB_OK;
    } else {
        if (t->identity && t->identity_column == i && (action == 1 || action == 4)) {
            db_free(db, c);
            return db_fail(db, DB_CONSTRAINT, 0, "an identity column takes no DEFAULT and stays NOT NULL");
        }
        if (action == 1 && db_is_generated(t, i)) {
            db_free(db, c);
            return db_fail(db, DB_CONSTRAINT, 0, "a generated column takes no DEFAULT");
        }
        c->column = *col;
        if (action == 1) {
            db_value_t value;
            char *sequence;
            db_value_clear(&value);
            status = DB_OK;
            sequence = NULL;
            if (db_sequence_default(definition)) {
                if (!db_is_numeric(col->type)) status = db_fail(db, DB_TYPE, 0, "a sequence default needs a numeric column");
                else {
                    sequence = db_copy(db, definition->sequence, strlen(definition->sequence));
                    if (!sequence) status = db_alloc_error(db);
                }
            } else if (db_expression_default(definition)) {
                /* SET DEFAULT now() + interval '1 day': checked against the column's type. */
                db_column_t probe;
                probe = *col;
                probe.clock_default = 4;
                probe.sequence = definition->sequence;
                status = db_default_check(db, &probe);
                if (status == DB_OK) {
                    sequence = db_copy(db, definition->sequence, strlen(definition->sequence));
                    if (!sequence) status = db_alloc_error(db);
                }
            } else if (definition->clock_default && definition->type == DB_TEXT) {
                if (col->type != DB_TEXT || (col->char_limit > 0 && col->char_limit < 36))
                    status = db_fail(db, DB_TYPE, 0, "a UUID default needs a character column of 36 or more");
            } else if (definition->clock_default && db_zoneless(definition->type) != db_zoneless(col->type))
                status = db_fail(db, DB_TYPE, 0, "current time default must match column type");
            if (status == DB_OK && !definition->clock_default && db_is_collection(col->type) &&
                definition->default_value.type == DB_TEXT) {
                /* SET DEFAULT '{a,b}': PostgreSQL's array literal. */
                db_stmt_t *scratch;
                db_value_t parsed;
                status = db_statement_new(db, &scratch);
                if (status == DB_OK) {
                    status = db_collection_literal(scratch, col, definition->default_value.u.basic.text.data,
                                                   definition->default_value.u.basic.text.size, &parsed);
                    if (status == DB_OK) status = db_copy_cell(db, col, &parsed, &value);
                    db_finalize(scratch);
                }
            } else if (status == DB_OK && !definition->clock_default)
                status = db_copy_cell(db, col, &definition->default_value, &value);
            if (status != DB_OK) { db_free(db, sequence); db_free(db, c); return status; }
            col->default_value = value;
            col->has_default = 1;
            col->domain_default = 0;
            col->clock_default = definition->clock_default;
            /* The replaced sequence stays with the change (c->column). */
            col->sequence = sequence;
        } else if (action == 2) {
            db_value_clear(&col->default_value);
            col->has_default = col->clock_default = col->domain_default = 0;
            col->sequence = NULL;
            /* A column of a domain falls back to the domain's default. */
            db_domain_inherit(db, col);
        } else if (action == 3) {
            db_row_holder_t held;
            memset(&held, 0, sizeof(held));
            for (i = 0; i < ds_vec_size(&t->rows); i++) {
                const db_value_t *row;
                row = db_row_peek(db, t, db_slot(t, i), &held);
                if (row && row[c->index].type == DB_NULL) {
                    db_row_holder_release(db, &held);
                    db_free(db, c);
                    return db_null_rows(db, t, col->name, 0);
                }
            }
            db_row_holder_release(db, &held);
            if (db->row_fault != DB_OK) {
                db_free(db, c);
                return db_row_fault_check(db);
            }
            col->not_null = 1;
        } else {
            db_unique_t *key;
            size_t k;
            key = db_unique_primary(t);
            for (k = 0; key && k < key->count && key->columns[k] != c->index; k++) {}
            if (col->primary || (key && k < key->count)) {
                db_free(db, c);
                return db_fail(db, DB_CONSTRAINT, 0, "primary key columns are NOT NULL");
            }
            if (t->period_name && (c->index == t->period_start || c->index == t->period_end)) {
                db_free(db, c);
                return db_fail(db, DB_CONSTRAINT, 0, "period columns are NOT NULL");
            }
            col->not_null = 0;
        }
    }
    if (change->kind == ST_ALTER_COLUMN) {
        c->after = *(db_column_t *)ds_vec_at(&t->columns, c->index);
        c->has_after = 1;
    }
    change->shape = c;
    t->version = ++db->layout_epoch;
    return DB_OK;
}

void db_undo_columns(db_t *db, db_change_t *change)
{
    db_table_t *t;
    db_column_change_t *c;
    ds_vec_t columns, rows;
    db_column_t *col;
    t = change->table;
    c = change->shape;
    if (change->kind == ST_ADD_COLUMN && c->action == 7 && c->generated_at < ds_vec_size(&t->generated)) {
        /* The added column's expression, listed last. */
        db_generated_t g;
        ds_vec_erase(&t->generated, c->generated_at, &g);
        db_free(db, g.text);
        c->action = 0;
    }
    if (c->rebuilt) {
        columns = t->columns; rows = t->rows;
        t->columns = c->columns; t->rows = c->rows; t->primary = c->primary;
        c->columns = columns; c->rows = rows;
        if (change->kind == ST_DROP_COLUMN) db_unique_shift(t, c->index, 1);
        if (change->kind == ST_DROP_COLUMN) db_index_shift(t, c->index, 1);
        if (change->kind == ST_DROP_COLUMN) db_foreign_key_shift(db, t, c->index, 1);
        if (change->kind == ST_DROP_COLUMN && t->identity && t->identity_column >= c->index) t->identity_column++;
        if (change->kind == ST_DROP_COLUMN && t->period_name) {
            if (t->period_start >= c->index) t->period_start++;
            if (t->period_end >= c->index) t->period_end++;
        }
        if (change->kind == ST_DROP_COLUMN) {
            size_t g;
            for (g = 0; g < ds_vec_size(&t->generated); g++)
                if (((db_generated_t *)ds_vec_at(&t->generated, g))->column >= c->index)
                    ((db_generated_t *)ds_vec_at(&t->generated, g))->column++;
            if (c->action == 8) {
                /* The dropped generated column's expression, back in place. */
                (void)ds_vec_insert(&t->generated, c->generated_at, &c->generated);
                c->action = 0;
            }
        }
    } else if (c->action == 6) {
        ds_vec_insert(&t->generated, c->generated_at, &c->generated);
        c->generated.text = NULL;
    } else {
        col = (db_column_t *)ds_vec_at(&t->columns, c->index);
        if (!col->domain_default && col->default_value.u.basic.text.data != c->column.default_value.u.basic.text.data)
            db_value_release(db, &col->default_value);
        /* SET DEFAULT's sequence, not the one the column had. */
        if (db_text_default(col) && (!db_text_default(&c->column) || col->sequence != c->column.sequence))
            db_free(db, col->sequence);
        *col = c->column;
        c->column.default_value.type = DB_NULL;
    }
    t->version = ++db->layout_epoch;
}

/* commit: drop the retired version; undo has already swapped versions, so
 * the retired one is the version the change created. */
void db_finish_columns(db_t *db, db_change_t *change, int commit)
{
    db_column_change_t *c;
    size_t added_width;
    c = change->shape;
    if (!c) return;
    if (c->rebuilt && change->kind == ST_ALTER_COLUMN) {
        /* SET DATA TYPE: the retired version owns its cells of the column
         * and, with a stored default, that default. */
        db_column_t *retired;
        retired = (db_column_t *)ds_vec_at(&c->columns, c->index);
        free_rows(db, &c->rows, c->index, 0);
        if (retired->has_default && !retired->clock_default && !retired->domain_default)
            db_value_release(db, &retired->default_value);
        ds_vec_destroy(&c->columns);
    } else if (c->rebuilt) {
        if (change->kind == ST_ADD_COLUMN) {
            added_width = ds_vec_size(&c->columns);
            /* Undo: the retired rows own only the added cell. */
            if (commit) free_rows(db, &c->rows, 0, 1);
            else {
                free_rows(db, &c->rows, added_width - 1, 0);
                db_free(db, c->column.name);
                db_free(db, c->column.domain);
                if (db_text_default(&c->column)) db_free(db, c->column.sequence);
                if (!c->column.domain_default) db_value_release(db, &c->column.default_value);
            }
        } else {
            /* Commit: the retired rows own only the dropped cell. */
            if (commit) {
                free_rows(db, &c->rows, c->index, 0);
                db_free(db, c->column.name);
                db_free(db, c->column.domain);
                if (db_text_default(&c->column)) db_free(db, c->column.sequence);
                if (c->action == 8) db_free(db, c->generated.text);
                if (!c->column.domain_default) db_value_release(db, &c->column.default_value);
            } else free_rows(db, &c->rows, 0, 1);
        }
        ds_vec_destroy(&c->columns);
    } else if (commit && (c->action == 1 || c->action == 2)) {
        /* The replaced or dropped default now belongs to the change alone. */
        if (!c->column.domain_default) db_value_release(db, &c->column.default_value);
        if (db_text_default(&c->column)) db_free(db, c->column.sequence);
    } else if (c->action == 6) db_free(db, c->generated.text);
    if (c->fill_owned) db_value_release(db, &c->fill);
    db_free(db, c);
    change->shape = NULL;
}
