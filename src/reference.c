#include "internal.h"
#include <stdio.h>

/* Referential constraints (FOREIGN KEY ... REFERENCES). The child table
 * owns each constraint and points at its parent table.
 *
 * A write statement first changes its table as usual. Then
 * db_enforce_references walks the journal entries that the statement
 * added. Phase one runs the referential actions (CASCADE, SET NULL,
 * SET DEFAULT) and RESTRICT checks, one generation of entries at a time,
 * so that cascades of cascades come out as further generations. Phase two
 * checks, against the final state, that every new or changed child row
 * has its parent and that no NO ACTION parent key in use has gone. Any
 * failure undoes the whole statement. Child rows are found by scanning
 * the child table once per constraint and generation, with the removed
 * parent keys in a hash map. */

#define DB_MAX_CASCADE_ENTRIES 100000

static db_foreign_key_t *fk_at(const db_table_t *t, size_t i)
{
    return *(db_foreign_key_t **)ds_vec_at((ds_vec_t *)&t->foreign_keys, i);
}

void db_foreign_key_free(db_t *db, db_foreign_key_t *fk)
{
    db_free(db, fk->name);
    db_free(db, fk->parent_name);
    db_free(db, fk);
    db->foreign_keys--;
}

void db_foreign_keys_destroy(db_t *db, db_table_t *t)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->foreign_keys); i++) db_foreign_key_free(db, fk_at(t, i));
    ds_vec_destroy(&t->foreign_keys);
}

/* ---- catalog questions --------------------------------------------------- */

int db_references_involved(db_t *db, const db_table_t *t)
{
    size_t cursor, i;
    const void *key;
    void *value;
    db_table_t *child;
    if (!db->foreign_keys) return 0;
    if (ds_vec_size(&t->foreign_keys)) return 1;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        child = *(db_table_t **)value;
        for (i = 0; i < ds_vec_size(&child->foreign_keys); i++)
            if (fk_at(child, i)->parent == t) return 1;
    }
    return 0;
}

/* Is t the parent of another table's constraint? */
int db_referenced_by_other(db_t *db, const db_table_t *t)
{
    size_t cursor, i;
    const void *key;
    void *value;
    db_table_t *child;
    if (!db->foreign_keys) return 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        child = *(db_table_t **)value;
        if (child == t) continue;
        for (i = 0; i < ds_vec_size(&child->foreign_keys); i++)
            if (fk_at(child, i)->parent == t) return 1;
    }
    return 0;
}

/* Does a constraint use this column of t, as a child or a parent column? */
int db_column_referenced(db_t *db, const db_table_t *t, size_t column)
{
    size_t cursor, i, j;
    const void *key;
    void *value;
    db_table_t *child;
    db_foreign_key_t *fk;
    if (!db->foreign_keys) return 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        child = *(db_table_t **)value;
        for (i = 0; i < ds_vec_size(&child->foreign_keys); i++) {
            fk = fk_at(child, i);
            for (j = 0; j < fk->count; j++)
                if ((child == t && fk->columns[j] == column) ||
                    (fk->parent == t && fk->parent_columns[j] == column)) return 1;
        }
    }
    return 0;
}

static void shift(size_t *columns, size_t count, size_t column, int delta)
{
    size_t j;
    for (j = 0; j < count; j++) {
        if (delta < 0 && columns[j] > column) columns[j]--;
        else if (delta > 0 && columns[j] >= column) columns[j]++;
    }
}

/* DROP COLUMN (delta -1) and its undo (+1) renumber the later columns. */
void db_foreign_key_shift(db_t *db, const db_table_t *t, size_t column, int delta)
{
    size_t cursor, i;
    const void *key;
    void *value;
    db_table_t *child;
    db_foreign_key_t *fk;
    if (!db->foreign_keys) return;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        child = *(db_table_t **)value;
        for (i = 0; i < ds_vec_size(&child->foreign_keys); i++) {
            fk = fk_at(child, i);
            if (child == t) shift(fk->columns, fk->count, column, delta);
            if (fk->parent == t) shift(fk->parent_columns, fk->count, column, delta);
        }
    }
}

/* The UNIQUE constraint whose columns are the referenced ones, or NULL
 * for the primary key. */
static db_unique_t *referenced_unique(const db_foreign_key_t *fk, const db_table_t *parent)
{
    db_unique_t *u;
    size_t i, j, k;
    for (i = 0; i < ds_vec_size(&parent->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&parent->uniques, i);
        /* A WITHOUT OVERLAPS key is unique only with its period. */
        if (u->count != fk->count || u->overlaps) continue;
        for (j = 0; j < u->count; j++) {
            for (k = 0; k < fk->count && fk->parent_columns[k] != u->columns[j]; k++) {}
            if (k == fk->count) break;
        }
        if (j == u->count) return u;
    }
    return NULL;
}

static int is_primary(const db_foreign_key_t *fk, const db_table_t *parent)
{
    return fk->count == 1 && parent->primary != DB_NONE && parent->primary == fk->parent_columns[0];
}

/* Does a constraint of another table, or of t, reference this UNIQUE? */
int db_unique_referenced(db_t *db, const db_table_t *t, const db_unique_t *u)
{
    size_t cursor, i;
    const void *key;
    void *value;
    db_table_t *child;
    db_foreign_key_t *fk;
    if (!db->foreign_keys) return 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        child = *(db_table_t **)value;
        for (i = 0; i < ds_vec_size(&child->foreign_keys); i++) {
            fk = fk_at(child, i);
            if (fk->parent == t && !is_primary(fk, t) && referenced_unique(fk, t) == u) return 1;
        }
    }
    return 0;
}

const char *db_foreign_key_target(const db_foreign_key_t *fk)
{
    db_unique_t *u;
    if (!fk->parent || is_primary(fk, fk->parent)) return NULL;
    u = referenced_unique(fk, fk->parent);
    return u ? u->name : NULL;
}

/* The 1-based place of the j-th referenced column in the referenced key. */
size_t db_foreign_key_position(const db_foreign_key_t *fk, size_t j)
{
    db_unique_t *u;
    size_t k;
    if (!fk->parent || is_primary(fk, fk->parent)) return 1;
    u = referenced_unique(fk, fk->parent);
    for (k = 0; u && k < u->count; k++)
        if (u->columns[k] == fk->parent_columns[j]) return k + 1;
    return j + 1;
}

/* Exact numbers compare with one another, DATE with TIMESTAMP; other
 * types only with themselves. */
static int key_class(int type)
{
    if (type == DB_INTEGER || db_is_wide(type)) return 1;
    if (type == DB_DATE || type == DB_TIMESTAMP) return 2;
    return 16 + type;
}

static db_status_t bind_parent(db_t *db, const db_table_t *t, db_foreign_key_t *fk, db_table_t *parent,
                               db_status_t code, size_t offset)
{
    db_column_t *child_col, *parent_col;
    size_t j;
    if (parent->view_text || parent->sequence || parent->info || !ds_vec_size(&parent->columns))
        return db_fail(db, code, offset, "a foreign key must reference a base table");
    for (j = 0; j < fk->count; j++)
        if (fk->columns[j] >= ds_vec_size(&t->columns) || fk->parent_columns[j] >= ds_vec_size(&parent->columns))
            return db_fail(db, code, offset, "invalid foreign key column");
    if (!is_primary(fk, parent) && !referenced_unique(fk, parent))
        return db_fail(db, code, offset, "referenced columns are not a PRIMARY KEY or UNIQUE constraint");
    for (j = 0; j < fk->count; j++) {
        child_col = (db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, fk->columns[j]);
        parent_col = (db_column_t *)ds_vec_at(&parent->columns, fk->parent_columns[j]);
        if (key_class(child_col->type) != key_class(parent_col->type))
            return db_fail(db, code, offset, "foreign key column types are incompatible");
    }
    fk->parent = parent;
    return DB_OK;
}

static db_status_t push_key(db_t *db, db_table_t *t, db_foreign_key_t *fk)
{
    if (ds_vec_push(&t->foreign_keys, &fk) != DS_OK) {
        db_free(db, fk->name);
        db_free(db, fk->parent_name);
        db_free(db, fk);
        return db_alloc_error(db);
    }
    db->foreign_keys++;
    return DB_OK;
}

/* CREATE TABLE: resolve the parent tables and referenced columns now, so
 * the constraints refer to the catalog as it is when the table appears. */
db_status_t db_attach_foreign_keys(db_stmt_t *s, db_table_t *t)
{
    db_t *db;
    db_foreign_key_def_t *def;
    db_foreign_key_t *fk;
    db_table_t *parent, **found;
    db_column_t *col;
    const char *name;
    size_t i, j, k;
    db_status_t status;
    db = s->db;
    for (i = 0; i < ds_vec_size(&s->foreign_key_defs); i++) {
        def = (db_foreign_key_def_t *)ds_vec_at(&s->foreign_key_defs, i);
        if (!strcmp(def->parent, t->name)) parent = t;
        else {
            name = def->parent;
            found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
            if (!found) return db_fail(db, DB_NOT_FOUND, def->offset, "unknown referenced table");
            parent = *found;
            if (parent->view_text || parent->sequence)
                return db_fail(db, DB_CONSTRAINT, def->offset, "a foreign key must reference a base table");
            /* A permanent row cannot depend on the connection's rows, nor
             * the reverse: one side would outlive the other. */
            if (!parent->temporary != !t->temporary)
                return db_fail(db, DB_CONSTRAINT, def->offset,
                               "a foreign key cannot join a temporary and a permanent table");
        }
        fk = (db_foreign_key_t *)db_calloc(db, 1, sizeof(*fk));
        if (!fk) return db_alloc_error(db);
        fk->count = def->count;
        memcpy(fk->columns, def->index, def->count * sizeof(*fk->columns));
        fk->on_delete = def->on_delete;
        fk->on_update = def->on_update;
        fk->match_full = def->match_full;
        fk->deferrable = def->deferrable;
        fk->initially_deferred = def->initially_deferred;
        status = DB_OK;
        if (!def->parent_count) {
            db_unique_t *key;
            key = db_unique_primary(parent);
            if (!db_has_primary(parent) || (key && key->overlaps))
                status = db_fail(db, DB_CONSTRAINT, def->offset, key ? "a foreign key cannot reference a WITHOUT OVERLAPS key" :
                                 "referenced table has no primary key");
            else if (def->count != (key ? key->count : 1))
                status = db_fail(db, DB_CONSTRAINT, def->offset, "foreign key and primary key widths differ");
            else if (key) memcpy(fk->parent_columns, key->columns, key->count * sizeof(*key->columns));
            else fk->parent_columns[0] = parent->primary;
        } else if (def->parent_count != def->count)
            status = db_fail(db, DB_CONSTRAINT, def->offset, "number of referencing and referenced columns differ");
        for (j = 0; status == DB_OK && j < def->parent_count; j++) {
            for (k = 0; k < ds_vec_size(&parent->columns); k++) {
                col = (db_column_t *)ds_vec_at(&parent->columns, k);
                if (!strcmp(col->name, def->parent_columns[j])) break;
            }
            if (k == ds_vec_size(&parent->columns))
                status = db_fail(db, DB_NOT_FOUND, def->offset, "unknown referenced column");
            fk->parent_columns[j] = k;
            for (k = 0; status == DB_OK && k < j; k++)
                if (fk->parent_columns[k] == fk->parent_columns[j])
                    status = db_fail(db, DB_CONSTRAINT, def->offset, "duplicate referenced column");
        }
        if (status == DB_OK) status = bind_parent(db, t, fk, parent, DB_CONSTRAINT, def->offset);
        if (status == DB_OK) {
            fk->name = db_copy(db, def->name, strlen(def->name));
            if (!fk->name) status = db_alloc_error(db);
        }
        if (status != DB_OK) { db_free(db, fk); return status; }
        status = push_key(db, t, fk);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* A stored constraint. Its parent is bound at once when the catalog has
 * it (a log record names the parent as it was then); otherwise when the
 * snapshot or log segment has been read. */
db_status_t db_foreign_key_load(db_t *db, db_table_t *t, const char *name, const char *parent,
                                const size_t *columns, const size_t *parent_columns, size_t count,
                                int on_delete, int on_update, int match_full, int deferral)
{
    db_foreign_key_t *fk;
    db_table_t **found;
    db_status_t status;
    fk = (db_foreign_key_t *)db_calloc(db, 1, sizeof(*fk));
    if (!fk) return db_alloc_error(db);
    fk->count = count;
    memcpy(fk->columns, columns, count * sizeof(*columns));
    memcpy(fk->parent_columns, parent_columns, count * sizeof(*parent_columns));
    fk->on_delete = on_delete;
    fk->on_update = on_update;
    fk->match_full = match_full;
    fk->deferrable = deferral & 1;
    fk->initially_deferred = (deferral >> 1) & 1;
    fk->name = db_copy(db, name, strlen(name));
    if (!fk->name) { db_free(db, fk); return db_alloc_error(db); }
    status = DB_OK;
    found = NULL;
    if (strcmp(parent, t->name)) found = (db_table_t **)ds_rh_map_get(&db->catalog, &parent);
    if (!strcmp(parent, t->name)) status = bind_parent(db, t, fk, t, DB_CORRUPT, 0);
    else if (found) status = bind_parent(db, t, fk, *found, DB_CORRUPT, 0);
    else {
        fk->parent_name = db_copy(db, parent, strlen(parent));
        if (!fk->parent_name) status = db_alloc_error(db);
    }
    if (status != DB_OK) {
        db_free(db, fk->name);
        db_free(db, fk);
        return status;
    }
    return push_key(db, t, fk);
}

db_status_t db_resolve_references(db_t *db)
{
    size_t cursor, i;
    const void *key;
    void *value;
    db_table_t *t, **parent;
    db_foreign_key_t *fk;
    const char *name;
    db_status_t status;
    if (!db->foreign_keys) return DB_OK;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        for (i = 0; i < ds_vec_size(&t->foreign_keys); i++) {
            fk = fk_at(t, i);
            if (fk->parent) continue;
            name = fk->parent_name;
            parent = name ? (db_table_t **)ds_rh_map_get(&db->catalog, &name) : NULL;
            if (!parent) return db_fail(db, DB_CORRUPT, 0, "foreign key references a missing table");
            status = bind_parent(db, t, fk, *parent, DB_CORRUPT, 0);
            if (status != DB_OK) return status;
            db_free(db, fk->parent_name);
            fk->parent_name = NULL;
        }
    }
    return DB_OK;
}

/* A DEFERRABLE constraint is checked at COMMIT while it is deferred in an
 * explicit transaction: INITIALLY DEFERRED, or a SET CONSTRAINTS of this
 * transaction. Referential actions never wait. */
int db_foreign_key_deferred(const db_t *db, const db_foreign_key_t *fk)
{
    if (!fk->deferrable || !db->transaction) return 0;
    return fk->mode_serial == db->transaction_serial ? fk->mode_deferred : fk->initially_deferred;
}

/* ---- keys ------------------------------------------------------------------ */

/* The constraint's key of a row: in the child's columns when `child`, else
 * the referenced columns of a parent row. Fills every cell; returns 1 for
 * a full key, 0 for one that takes no part (MATCH SIMPLE with a NULL, or
 * all NULL), -1 for a partly NULL key under MATCH FULL. */
static int row_key(const db_foreign_key_t *fk, const db_value_t *row, int child, db_value_t *key)
{
    size_t j, nulls;
    nulls = 0;
    for (j = 0; j < fk->count; j++) {
        key[j] = row[child ? fk->columns[j] : fk->parent_columns[j]];
        if (key[j].type == DB_NULL) nulls++;
    }
    if (!nulls) return 1;
    if (fk->match_full && nulls != fk->count) return -1;
    return 0;
}

/* Borrow the slot number from the visible primary or UNIQUE map. */
static const size_t *parent_slot(const db_foreign_key_t *fk, const db_value_t *key)
{
    db_table_t *parent;
    db_unique_t *u;
    db_value_t tuple[DB_MAX_COLUMNS];
    db_key_t pk;
    size_t j, k;
    parent = fk->parent;
    if (is_primary(fk, parent)) {
        if (!db_primary_key(&key[0], &pk)) return NULL;
        return db_keymap_get(&parent->index, &pk);
    }
    u = referenced_unique(fk, parent);
    if (!u) return NULL;
    for (j = 0; j < u->count; j++) {
        for (k = 0; fk->parent_columns[k] != u->columns[j]; k++) {}
        tuple[j] = key[k];
    }
    db_unique_tag(u, tuple);
    return (const size_t *)db_map_get(&u->map, tuple);
}

static int same_key(const db_foreign_key_t *fk, const db_value_t *a, const db_value_t *b)
{
    size_t j;
    for (j = 0; j < fk->count; j++) {
        if ((a[j].type == DB_NULL) != (b[j].type == DB_NULL)) return 0;
        if (a[j].type != DB_NULL && db_compare_values(&a[j], &b[j])) return 0;
    }
    return 1;
}

static db_status_t child_violation(db_t *db, const db_foreign_key_t *fk)
{
    char message[160];
    sprintf(message, "insert or update violates foreign key %.63s", fk->name);
    return db_fail(db, DB_CONSTRAINT, 0, message);
}

static db_status_t parent_violation(db_t *db, const db_foreign_key_t *fk, const db_table_t *child)
{
    char message[192];
    sprintf(message, "key is still referenced from %.63s by foreign key %.63s", child->name, fk->name);
    return db_fail(db, DB_CONSTRAINT, 0, message);
}

/* Which constraints a check pass covers: at a statement's end the
 * immediate ones; at COMMIT or SET CONSTRAINTS ... IMMEDIATE the deferred
 * ones, or one of them. */
typedef struct check_scope {
    int deferred;
    const db_foreign_key_t *only;
} check_scope_t;

static int in_scope(const db_t *db, const check_scope_t *scope, const db_foreign_key_t *fk)
{
    if (scope->only) return fk == scope->only;
    return db_foreign_key_deferred(db, fk) == scope->deferred;
}

static void tag_parent_keys(const db_foreign_key_t *fk, db_value_t *key);

/* Keep snapshot visibility, but never accept a parent that disappeared
 * or no longer has this key. An unrelated change to its payload is fine.
 * A replacement in a different slot requires a transaction retry. */
static db_status_t check_parent(db_t *db, const db_foreign_key_t *fk, db_value_t *key)
{
    const size_t *pos;
    const db_edit_t *edit;
    db_value_t latest[DB_MAX_COLUMNS];
    pos = parent_slot(fk, key);
    if (!pos) return child_violation(db, fk);
    if (!db->hidden) return DB_OK;
    edit = db_snapshot_last_edit(db, fk->parent, *pos);
    if (!edit) return DB_OK;
    if (edit->after && row_key(fk, edit->after, 0, latest) > 0) {
        tag_parent_keys(fk, key);
        tag_parent_keys(fk, latest);
        if (same_key(fk, key, latest)) return DB_OK;
    }
    return db_fail_state(db, "40001", DB_CONSTRAINT, 0,
                         "could not serialize foreign key check: referenced key changed after snapshot");
}

/* A new or changed child row must have its parent. Rows that an action
 * set to a default value are checked here too, so every changed row is. */
static db_status_t check_child_row(db_t *db, db_table_t *t, const db_value_t *row, const check_scope_t *scope)
{
    db_foreign_key_t *fk;
    db_value_t key[DB_MAX_COLUMNS];
    size_t i;
    int state;
    for (i = 0; i < ds_vec_size(&t->foreign_keys); i++) {
        fk = fk_at(t, i);
        if (!in_scope(db, scope, fk)) continue;
        state = row_key(fk, row, 1, key);
        if (state < 0) {
            char message[160];
            sprintf(message, "MATCH FULL foreign key %.63s is partly NULL", fk->name);
            return db_fail(db, DB_CONSTRAINT, 0, message);
        }
        if (state) {
            db_status_t status;
            status = check_parent(db, fk, key);
            if (status != DB_OK) return status;
        }
    }
    return DB_OK;
}

static db_status_t validate_rows(db_t *db, db_table_t *t, const db_foreign_key_t *fk, db_row_holder_t *held)
{
    db_row_slot_t *slot;
    db_value_t key[DB_MAX_COLUMNS];
    size_t pos;
    int state;
    for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        slot = db_slot(t, pos);
        if (!slot->stored) continue;
        state = row_key(fk, db_row_peek(db, t, slot, held), 1, key);
        if (state < 0) {
            char message[160];
            sprintf(message, "MATCH FULL foreign key %.63s is partly NULL", fk->name);
            return db_fail(db, DB_CONSTRAINT, 0, message);
        }
        if (state && !parent_slot(fk, key)) return child_violation(db, fk);
    }
    return DB_OK;
}

/* ALTER TABLE ... ADD FOREIGN KEY: the rows the table holds must comply. */
db_status_t db_validate_foreign_key(db_t *db, db_table_t *t, const db_foreign_key_t *fk)
{
    db_row_holder_t held;
    db_status_t status;
    memset(&held, 0, sizeof(held));
    status = validate_rows(db, t, fk, &held);
    db_row_holder_release(db, &held);
    return status == DB_OK ? db_row_fault_check(db) : status;
}

db_status_t db_check_references(db_t *db, db_table_t *t)
{
    db_row_slot_t *slot;
    db_foreign_key_t *fk;
    db_value_t key[DB_MAX_COLUMNS];
    db_row_holder_t held;
    size_t i, pos;
    int state;
    memset(&held, 0, sizeof(held));
    for (i = 0; i < ds_vec_size(&t->foreign_keys); i++) {
        fk = fk_at(t, i);
        if (!fk->parent || fk->parent->disk || t->disk) continue;
        for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
            slot = db_slot(t, pos);
            if (!slot->stored) continue;
            state = row_key(fk, db_row_peek(db, t, slot, &held), 1, key);
            if (state < 0 || (state > 0 && !parent_slot(fk, key))) {
                db_row_holder_release(db, &held);
                return db_fail(db, DB_CORRUPT, 0, "stored row violates a foreign key");
            }
        }
    }
    db_row_holder_release(db, &held);
    return db_row_fault_check(db);
}

/* ---- referential actions --------------------------------------------------- */

typedef struct fk_ref {
    db_table_t *child;
    db_foreign_key_t *fk;
} fk_ref_t;

/* The CHECK and generated-column programs of tables that actions change,
 * compiled once per statement from an UPDATE of the table. */
typedef struct rules_cache {
    ds_vec_t tables;               /* db_table_t * */
    ds_vec_t rules;                /* db_stmt_t * */
} rules_cache_t;

static void quote_name(char *out, const char *name)
{
    size_t n;
    n = 0;
    out[n++] = '"';
    for (; *name; name++) {
        out[n++] = *name;
        if (*name == '"') out[n++] = '"';
    }
    out[n++] = '"';
    out[n] = '\0';
}

/* A prepared UPDATE of t compiles its CHECK and generated-column programs:
 * db_check_row and db_generate can then run them on any row of t. */
db_status_t db_rules_statement(db_t *db, db_table_t *t, db_stmt_t **out)
{
    char sql[300], table[130], column[130];
    db_scope_t scope;
    db_status_t status;
    quote_name(table, t->name);
    quote_name(column, ((db_column_t *)ds_vec_at(&t->columns, 0))->name);
    sprintf(sql, "UPDATE %s SET %s = DEFAULT", table, column);
    db_scope_enter(db, &scope, t->name);
    status = db_prepare(db, sql, out);
    db_scope_leave(db, &scope);
    return status;
}

static db_status_t rules_for(db_t *db, rules_cache_t *cache, db_table_t *t, db_stmt_t **out)
{
    db_stmt_t *rules;
    size_t i;
    db_status_t status;
    *out = NULL;
    if (!ds_vec_size(&t->checks) && !ds_vec_size(&t->generated) && !db_has_domain_columns(t)) return DB_OK;
    for (i = 0; i < ds_vec_size(&cache->tables); i++)
        if (*(db_table_t **)ds_vec_at(&cache->tables, i) == t) {
            *out = *(db_stmt_t **)ds_vec_at(&cache->rules, i);
            return DB_OK;
        }
    if (ds_vec_reserve(&cache->tables, ds_vec_size(&cache->tables) + 1) != DS_OK ||
        ds_vec_reserve(&cache->rules, ds_vec_size(&cache->rules) + 1) != DS_OK) return db_alloc_error(db);
    status = db_rules_statement(db, t, &rules);
    if (status != DB_OK) return status;
    ds_vec_push(&cache->tables, &t);
    ds_vec_push(&cache->rules, &rules);
    *out = rules;
    return DB_OK;
}

/* The new version of a child row for SET NULL, SET DEFAULT or an ON
 * UPDATE CASCADE to new_key. */
static db_status_t acted_row(db_t *db, db_table_t *child, const db_foreign_key_t *fk, int action,
                             const db_value_t *before, const db_value_t *new_key, db_stmt_t *rules,
                             db_value_t **out)
{
    db_value_t values[DB_MAX_COLUMNS], *row;
    db_column_t *col;
    size_t i, j, width;
    db_status_t status;
    width = ds_vec_size(&child->columns);
    memcpy(values, before, width * sizeof(*values));
    for (j = 0; j < fk->count; j++) {
        col = (db_column_t *)ds_vec_at(&child->columns, fk->columns[j]);
        if (action == REF_CASCADE) values[fk->columns[j]] = new_key[j];
        else if (action == REF_SET_DEFAULT && col->has_default && !col->clock_default)
            values[fk->columns[j]] = col->default_value;
        else db_value_clear(&values[fk->columns[j]]);
    }
    row = (db_value_t *)db_calloc(db, width, sizeof(*row));
    if (!row) return db_alloc_error(db);
    for (i = 0; i < width; i++) {
        status = db_copy_cell(db, (db_column_t *)ds_vec_at(&child->columns, i), &values[i], &row[i]);
        if (status != DB_OK) { db_row_destroy(db, row, width); return status; }
    }
    if (rules) {
        status = ds_vec_size(&rules->generated) ? db_generate(rules, row) : DB_OK;
        if (status == DB_OK && DB_HAS_CHECKS(rules)) status = db_check_row(rules, row);
        if (status != DB_OK) { db_row_destroy(db, row, width); return status; }
    }
    *out = row;
    return DB_OK;
}

/* Keys compare under the parent key's collations (F690). */
static void tag_parent_keys(const db_foreign_key_t *fk, db_value_t *key)
{
    db_column_t *col;
    size_t j;
    if (!fk->parent) return;
    for (j = 0; j < fk->count; j++) {
        if (key[j].type != DB_TEXT) continue;
        col = (db_column_t *)ds_vec_at(&fk->parent->columns, fk->parent_columns[j]);
        if (col->collation) key[j].zone = (short)(DB_COLLATE_TAG | col->collation);
    }
}

/* 1 when the parent key compares as the referencing columns do. */
static int same_collations(const db_table_t *child, const db_foreign_key_t *fk)
{
    size_t j;
    if (!fk->parent) return 1;
    for (j = 0; j < fk->count; j++)
        if (((db_column_t *)ds_vec_at((ds_vec_t *)&fk->parent->columns, fk->parent_columns[j]))->collation !=
            ((db_column_t *)ds_vec_at((ds_vec_t *)&child->columns, fk->columns[j]))->collation) return 0;
    return 1;
}

static int slot_order(const void *a, const void *b)
{
    size_t x, y;
    x = *(const size_t *)a;
    y = *(const size_t *)b;
    return (x > y) - (x < y);
}

/* For an index or UNIQUE map whose columns are the referencing columns in
 * any order: the place in fk->columns of each of its columns. */
static int same_columns(const size_t *columns, size_t count, const db_foreign_key_t *fk, size_t *order)
{
    size_t j, k;
    if (count != fk->count) return 0;
    for (j = 0; j < count; j++) {
        for (k = 0; k < fk->count && fk->columns[k] != columns[j]; k++) {}
        if (k == fk->count) return 0;
        order[j] = k;
    }
    return 1;
}

/* Child slots that may reference one of the removed keys, sorted and
 * distinct, read from an index or UNIQUE map on the referencing columns.
 * Without one, *scan is set and every row must be examined. */
static db_status_t child_candidates(db_t *db, db_table_t *child, const db_foreign_key_t *fk,
                                    const db_value_t *keys, size_t count, size_t **out, size_t *n, int *scan)
{
    db_index_t *ix;
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS];
    size_t order[DB_MAX_COLUMNS], i, j, r, found, capacity, *slots, *slot;
    *out = NULL;
    *n = 0;
    *scan = 1;
    ix = NULL;
    u = NULL;
    for (i = 0; !ix && i < ds_vec_size(&child->indexes); i++) {
        size_t c;
        ix = *(db_index_t **)ds_vec_at(&child->indexes, i);
        if (!same_columns(ix->columns, ix->count, fk, order)) ix = NULL;
        /* An index holds values as they are: not for collated columns. */
        for (c = 0; ix && c < ix->count; c++)
            if (((db_column_t *)ds_vec_at(&child->columns, ix->columns[c]))->collation) ix = NULL;
    }
    for (i = 0; !ix && !u && i < ds_vec_size(&child->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&child->uniques, i);
        if (u->overlaps || !same_columns(u->columns, u->count, fk, order)) u = NULL;
    }
    if ((!ix && !u) || child->disk || !same_collations(child, fk)) return DB_OK;
    *scan = 0;
    capacity = count + 16;
    slots = (size_t *)db_alloc(db, capacity * sizeof(size_t));
    if (!slots) return db_alloc_error(db);
    for (r = 0; r < count; r++) {
        for (j = 0; j < fk->count; j++) key[j] = keys[2 * r * fk->count + order[j]];
        slot = NULL;
        if (u) {
            db_unique_tag(u, key);
            slot = (size_t *)db_map_get(&u->map, key);
            found = slot != NULL;
        } else found = db_index_find(db, ix, child, key, NULL, 0);
        if (*n + found > capacity) {
            size_t *bigger;
            capacity = (*n + found) * 2;
            if (capacity > DB_NONE / sizeof(size_t)) { db_free(db, slots); return db_fail(db, DB_LIMIT, 0, "too many referencing rows"); }
            bigger = (size_t *)db_alloc(db, capacity * sizeof(size_t));
            if (!bigger) { db_free(db, slots); return db_alloc_error(db); }
            memcpy(bigger, slots, *n * sizeof(size_t));
            db_free(db, slots);
            slots = bigger;
        }
        if (u && found) slots[(*n)++] = *slot;
        else if (!u) *n += db_index_find(db, ix, child, key, slots + *n, found);
    }
    if (*n > 1) {
        qsort(slots, *n, sizeof(size_t), slot_order);
        for (i = j = 1; i < *n; i++) if (slots[i] != slots[j - 1]) slots[j++] = slots[i];
        *n = j;
    }
    *out = slots;
    return DB_OK;
}

/* A parent-side action cannot silently miss a newly referencing row or
 * cascade into a version this snapshot cannot see. Match after-images
 * against the very same map as the action. An intermediate matching
 * version can conservatively cause a retry. Retained rows are pinned. */
static db_status_t check_new_children(db_t *db, const db_table_t *child,
                                      const db_foreign_key_t *fk, const db_map_t *removed)
{
    const ds_vec_t *journal;
    db_value_t key[DB_MAX_COLUMNS];
    size_t i, j, k;
    for (i = 0; (journal = db_snapshot_journal(db, i)) != NULL; i++)
        for (j = 0; j < ds_vec_size((ds_vec_t *)journal); j++) {
            const db_change_t *entry;
            entry = (const db_change_t *)ds_vec_at((ds_vec_t *)journal, j);
            if (entry->table != child || entry->kind == ST_DELETE) continue;
            for (k = 0; k < ds_vec_size((ds_vec_t *)&entry->items); k++) {
                const db_value_t *row;
                const void *item;
                if (DB_INTERRUPTED(db)) return DB_CANCELLED;
                item = ds_vec_at((ds_vec_t *)&entry->items, k);
                row = entry->kind == ST_INSERT ? *(db_value_t *const *)item : ((const db_edit_t *)item)->after;
                if (!row || row_key(fk, row, 1, key) <= 0) continue;
                tag_parent_keys(fk, key);
                if (db_map_contains(removed, key))
                    return db_fail_state(db, "40001", DB_CONSTRAINT, 0,
                                         "could not serialize foreign key action: child changed after snapshot");
            }
        }
    return DB_OK;
}

/* Find the child rows that reference one of `count` removed parent keys
 * (pairs of old and new key in `keys`). NO ACTION and RESTRICT refuse;
 * the other actions add one journal entry for the child table. */
static db_status_t act_on_child(db_t *db, db_table_t *child, db_foreign_key_t *fk, db_value_t *keys,
                                size_t count, int deleting, int action, rules_cache_t *cache)
{
    db_map_t removed;
    db_change_t change;
    db_edit_t edit;
    db_value_t key[DB_MAX_COLUMNS], *before;
    db_row_slot_t *slot;
    db_row_holder_t held;
    db_stmt_t *rules;
    size_t width, pos, r, *hit, columns, *candidates, candidate_count, at, end;
    ds_status_t rc;
    db_status_t status;
    int scan;
    memset(&held, 0, sizeof(held));
    columns = fk->count;
    status = db_tuple_map_db(db, &removed, &columns, sizeof(size_t), DB_MAP_ROLE_OTHER);
    if (status != DB_OK) return status;
    if (db_map_reserve(&removed, count) != DS_OK) {
        db_map_destroy(&removed);
        return db_alloc_error(db);
    }
    for (r = 0; r < count; r++) {
        db_value_t tagged[DB_MAX_COLUMNS];
        memcpy(tagged, keys + 2 * r * fk->count, fk->count * sizeof(*tagged));
        tag_parent_keys(fk, tagged);
        rc = db_map_insert(&removed, tagged, &r);
        if (rc != DS_OK && rc != DS_EXISTS) {
            db_map_destroy(&removed);
            return db_alloc_error(db);
        }
    }
    if (db->hidden) {
        status = check_new_children(db, child, fk, &removed);
        if (status != DB_OK) {
            db_map_destroy(&removed);
            return status;
        }
    }
    width = ds_vec_size(&child->columns);
    memset(&change, 0, sizeof(change));
    change.kind = action == REF_CASCADE && deleting ? ST_DELETE : ST_UPDATE;
    change.table = child;
    change.name = child->name;
    /* An action sets the referencing columns: UPDATE OF triggers on others
     * do not fire. */
    for (r = 0; change.kind == ST_UPDATE && r < fk->count; r++)
        change.assigned[fk->columns[r] / 8] |= (unsigned char)(1 << (fk->columns[r] % 8));
    ds_vec_init(&change.items, sizeof(db_edit_t), &db->context);
    rules = NULL;
    status = DB_OK;
    if (change.kind == ST_UPDATE && action != REF_NO_ACTION && action != REF_RESTRICT)
        status = rules_for(db, cache, child, &rules);
    candidates = NULL;
    candidate_count = 0;
    scan = 1;
    if (status == DB_OK) status = child_candidates(db, child, fk, keys, count, &candidates, &candidate_count, &scan);
    end = scan ? ds_vec_size(&child->rows) : candidate_count;
    for (at = 0; status == DB_OK && at < end; at++) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        pos = scan ? at : candidates[at];
        slot = db_slot(child, pos);
        if (!slot->stored || row_key(fk, db_row_peek(db, child, slot, &held), 1, key) <= 0) continue;
        tag_parent_keys(fk, key);
        hit = (size_t *)db_map_get(&removed, key);
        if (!hit) continue;
        if (action == REF_NO_ACTION || action == REF_RESTRICT) { status = parent_violation(db, fk, child); break; }
        /* The row changes: the slot's own, back in memory (evict.c). */
        status = db_row_load(db, child, slot, &before);
        if (status != DB_OK) break;
        edit.position = pos;
        edit.before = before;
        edit.after = NULL;
        if (change.kind == ST_UPDATE) {
            status = acted_row(db, child, fk, action, before, keys + (2 * *hit + 1) * fk->count,
                               rules, &edit.after);
            if (status != DB_OK) break;
        }
        if (ds_vec_push(&change.items, &edit) != DS_OK) {
            db_row_destroy(db, edit.after, width);
            status = db_alloc_error(db);
        }
    }
    db_row_holder_release(db, &held);
    if (status == DB_OK) status = db_row_fault_check(db);
    db_map_destroy(&removed);
    db_free(db, candidates);
    if (status == DB_OK && ds_vec_size(&change.items)) {
        change.count = ds_vec_size(&change.items);
        if (ds_vec_reserve(&db->journal, ds_vec_size(&db->journal) + 1) != DS_OK) status = db_alloc_error(db);
        else status = db_apply_edits(db, &change, 0);
        if (status == DB_OK) {
            ds_vec_push(&db->journal, &change);
            return DB_OK;
        }
    }
    db_release_change(db, &change, 0);
    return status;
}

/* Parent keys that the journal entries [start, end) removed through one
 * constraint: keys of deleted rows, or keys an UPDATE changed. In the
 * final pass (NO ACTION) a key that the parent holds again is not gone. */
static db_status_t parent_changes(db_t *db, const fk_ref_t *ref, size_t start, size_t end, int deleting,
                                  int final, rules_cache_t *cache)
{
    db_foreign_key_t *fk;
    db_change_t *entry;
    db_edit_t *edit;
    db_value_t *keys, *old, *fresh;
    size_t i, j, n, count;
    int state;
    db_status_t status;
    fk = ref->fk;
    n = 0;
    for (i = start; i < end; i++) {
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->table == fk->parent && entry->kind == (deleting ? ST_DELETE : ST_UPDATE))
            n += ds_vec_size(&entry->items);
    }
    if (!n) return DB_OK;
    keys = (db_value_t *)db_alloc(db, n * 2 * fk->count * sizeof(*keys));
    if (!keys) return db_alloc_error(db);
    count = 0;
    for (i = start; i < end; i++) {
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->table != fk->parent || entry->kind != (deleting ? ST_DELETE : ST_UPDATE)) continue;
        for (j = 0; j < ds_vec_size(&entry->items); j++) {
            edit = (db_edit_t *)ds_vec_at(&entry->items, j);
            old = keys + 2 * count * fk->count;
            fresh = old + fk->count;
            if (!edit->before || row_key(fk, edit->before, 0, old) <= 0) continue;
            if (!deleting) {
                state = row_key(fk, edit->after, 0, fresh);
                if (state > 0 && same_key(fk, old, fresh)) continue;
            }
            if (final && parent_slot(fk, old)) continue;
            count++;
        }
    }
    status = count ? act_on_child(db, ref->child, fk, keys, count, deleting,
                                  deleting ? fk->on_delete : fk->on_update, cache) : DB_OK;
    db_free(db, keys);
    return status;
}

static db_status_t gather(db_t *db, ds_vec_t *refs)
{
    size_t cursor, i;
    const void *key;
    void *value;
    fk_ref_t ref;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        ref.child = *(db_table_t **)value;
        for (i = 0; i < ds_vec_size(&ref.child->foreign_keys); i++) {
            ref.fk = fk_at(ref.child, i);
            if (ds_vec_push(refs, &ref) != DS_OK) return db_alloc_error(db);
        }
    }
    return DB_OK;
}

static db_status_t final_checks(db_t *db, ds_vec_t *refs, size_t mark, rules_cache_t *cache,
                                const check_scope_t *scope)
{
    db_change_t *entry;
    db_edit_t *edit;
    db_row_slot_t *slot;
    db_table_t *t;
    fk_ref_t *ref;
    size_t i, j, end;
    db_status_t status;
    end = ds_vec_size(&db->journal);
    status = DB_OK;
    for (i = mark; status == DB_OK && i < end; i++) {
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        t = entry->table;
        if (!t || t->detached || !ds_vec_size(&t->foreign_keys)) continue;
        if (entry->kind == ST_INSERT) {
            for (j = 0; status == DB_OK && j < entry->count && entry->first + j < ds_vec_size(&t->rows); j++) {
                /* The transaction's own rows: never evicted (evict.c). */
                slot = db_slot(t, entry->first + j);
                if (slot->stored) status = check_child_row(db, t, slot->stored, scope);
            }
        } else if (entry->kind == ST_UPDATE) {
            for (j = 0; status == DB_OK && j < ds_vec_size(&entry->items); j++) {
                edit = (db_edit_t *)ds_vec_at(&entry->items, j);
                if (edit->after && db_slot(t, edit->position)->stored == edit->after)
                    status = check_child_row(db, t, edit->after, scope);
            }
        }
    }
    for (i = 0; status == DB_OK && i < ds_vec_size(refs); i++) {
        ref = (fk_ref_t *)ds_vec_at(refs, i);
        if (!in_scope(db, scope, ref->fk)) continue;
        if (ref->fk->on_delete == REF_NO_ACTION) status = parent_changes(db, ref, mark, end, 1, 1, cache);
        if (status == DB_OK && ref->fk->on_update == REF_NO_ACTION)
            status = parent_changes(db, ref, mark, end, 0, 1, cache);
    }
    return status;
}

/* COMMIT, or SET CONSTRAINTS ... IMMEDIATE for `only`: the deferred
 * constraints must hold for every change of the transaction. */
db_status_t db_check_deferred(db_t *db, const db_foreign_key_t *only)
{
    ds_vec_t refs;
    rules_cache_t cache;
    check_scope_t scope;
    fk_ref_t *ref;
    size_t i;
    int any;
    db_status_t status;
    if (!db->foreign_keys || !db->transaction) return DB_OK;
    ds_vec_init(&refs, sizeof(fk_ref_t), &db->context);
    ds_vec_init(&cache.tables, sizeof(db_table_t *), &db->context);
    ds_vec_init(&cache.rules, sizeof(db_stmt_t *), &db->context);
    status = gather(db, &refs);
    for (i = any = 0; status == DB_OK && i < ds_vec_size(&refs); i++) {
        ref = (fk_ref_t *)ds_vec_at(&refs, i);
        if (only ? ref->fk == only : db_foreign_key_deferred(db, ref->fk)) any = 1;
    }
    scope.deferred = 1;
    scope.only = only;
    if (status == DB_OK && any) status = final_checks(db, &refs, 0, &cache, &scope);
    for (i = 0; i < ds_vec_size(&cache.rules); i++) db_finalize(*(db_stmt_t **)ds_vec_at(&cache.rules, i));
    ds_vec_destroy(&cache.tables);
    ds_vec_destroy(&cache.rules);
    ds_vec_destroy(&refs);
    return status;
}

static int assertion_deferrable(const db_table_t *t)
{
    const char *condition;
    size_t length;
    int deferrable, deferred;
    return db_assertion_parse(t->view_text, &deferrable, &deferred, &condition, &length) == DB_OK && deferrable;
}

/* SET CONSTRAINTS {ALL | name, ...} {DEFERRED | IMMEDIATE}. Making a
 * deferred constraint immediate checks it at once; a violation leaves
 * every mode as it was. */
db_status_t db_set_constraints(db_stmt_t *s)
{
    db_t *db;
    size_t cursor, i, n, found;
    const void *key;
    void *value;
    db_table_t *t;
    db_foreign_key_t *fk;
    db_check_def_t *name;
    db_status_t status;
    int pass;
    db = s->db;
    if (!db->transaction) return DB_OK;
    for (n = 0; n < ds_vec_size(&s->check_defs); n++) {
        name = (db_check_def_t *)ds_vec_at(&s->check_defs, n);
        found = 0;
        cursor = 0;
        while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
            t = *(db_table_t **)value;
            for (i = 0; i < ds_vec_size(&t->foreign_keys); i++) {
                fk = fk_at(t, i);
                if (strcmp(fk->name, name->name)) continue;
                if (!fk->deferrable) return db_fail(db, DB_CONSTRAINT, name->offset, "constraint is not deferrable");
                found = 1;
            }
            if (db_is_assertion(t) && !strcmp(t->name, name->name)) {
                if (!assertion_deferrable(t))
                    return db_fail(db, DB_CONSTRAINT, name->offset, "constraint is not deferrable");
                found = 1;
            }
        }
        if (!found) return db_fail(db, DB_NOT_FOUND, name->offset, "unknown deferrable constraint");
    }
    /* Pass 0 checks what becomes immediate; pass 1 sets the modes. */
    for (pass = 0; pass < 2; pass++) {
        if (pass == 0 && s->constraints_deferred) continue;
        cursor = 0;
        while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
            t = *(db_table_t **)value;
            for (i = 0; i < ds_vec_size(&t->foreign_keys); i++) {
                fk = fk_at(t, i);
                if (!fk->deferrable) continue;
                for (n = 0; n < ds_vec_size(&s->check_defs); n++)
                    if (!strcmp(fk->name, ((db_check_def_t *)ds_vec_at(&s->check_defs, n))->name)) break;
                if (ds_vec_size(&s->check_defs) && n == ds_vec_size(&s->check_defs)) continue;
                if (pass == 0) {
                    if (!db_foreign_key_deferred(db, fk)) continue;
                    status = db_check_deferred(db, fk);
                    if (status != DB_OK) return status;
                } else {
                    fk->mode_serial = db->transaction_serial;
                    fk->mode_deferred = s->constraints_deferred;
                }
            }
            if (!db_is_assertion(t) || !assertion_deferrable(t)) continue;
            for (n = 0; n < ds_vec_size(&s->check_defs); n++)
                if (!strcmp(t->name, ((db_check_def_t *)ds_vec_at(&s->check_defs, n))->name)) break;
            if (ds_vec_size(&s->check_defs) && n == ds_vec_size(&s->check_defs)) continue;
            if (pass == 0) {
                status = db_check_assertions(db, 0, 1, t);
                if (status != DB_OK) return status;
            } else {
                t->mode_serial = db->transaction_serial;
                t->mode_deferred = s->constraints_deferred;
            }
        }
    }
    return DB_OK;
}

db_status_t db_enforce_references(db_t *db, size_t mark)
{
    ds_vec_t refs;
    rules_cache_t cache;
    fk_ref_t *ref;
    size_t start, end, i;
    db_status_t status;
    ds_vec_init(&refs, sizeof(fk_ref_t), &db->context);
    ds_vec_init(&cache.tables, sizeof(db_table_t *), &db->context);
    ds_vec_init(&cache.rules, sizeof(db_stmt_t *), &db->context);
    status = gather(db, &refs);
    /* Phase one: actions and RESTRICT, a generation of entries at a time. */
    for (start = mark; status == DB_OK && start < ds_vec_size(&db->journal); start = end) {
        end = ds_vec_size(&db->journal);
        if (end - mark > DB_MAX_CASCADE_ENTRIES) {
            status = db_fail(db, DB_LIMIT, 0, "too many cascaded changes");
            break;
        }
        for (i = 0; status == DB_OK && i < ds_vec_size(&refs); i++) {
            ref = (fk_ref_t *)ds_vec_at(&refs, i);
            if (ref->fk->on_delete != REF_NO_ACTION) status = parent_changes(db, ref, start, end, 1, 0, &cache);
            if (status == DB_OK && ref->fk->on_update != REF_NO_ACTION)
                status = parent_changes(db, ref, start, end, 0, 0, &cache);
        }
    }
    /* Phase two: what must hold once the statement and its actions are done. */
    if (status == DB_OK) {
        check_scope_t scope;
        scope.deferred = 0;
        scope.only = NULL;
        status = final_checks(db, &refs, mark, &cache, &scope);
    }
    for (i = 0; i < ds_vec_size(&cache.rules); i++) db_finalize(*(db_stmt_t **)ds_vec_at(&cache.rules, i));
    ds_vec_destroy(&cache.tables);
    ds_vec_destroy(&cache.rules);
    ds_vec_destroy(&refs);
    return status;
}
