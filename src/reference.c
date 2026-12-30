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
/* The parent's key on the referenced columns: a deferrable one only when
 * `deferrable` (none can be referenced, as in PostgreSQL: its rows can
 * share a key until COMMIT). */
static db_unique_t *matching_unique(const db_foreign_key_t *fk, const db_table_t *parent, int deferrable)
{
    db_unique_t *u;
    size_t i, j, k;
    for (i = 0; i < ds_vec_size(&parent->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&parent->uniques, i);
        /* A WITHOUT OVERLAPS key is unique only with its period. */
        if (u->count != fk->count || u->overlaps || u->deferrable != deferrable) continue;
        for (j = 0; j < u->count; j++) {
            for (k = 0; k < fk->count && fk->parent_columns[k] != u->columns[j]; k++) {}
            if (k == fk->count) break;
        }
        if (j == u->count) return u;
    }
    return NULL;
}

static db_unique_t *referenced_unique(const db_foreign_key_t *fk, const db_table_t *parent)
{
    return matching_unique(fk, parent, 0);
}

static int is_primary(const db_foreign_key_t *fk, const db_table_t *parent)
{
    return !fk->temporal && fk->count == 1 && parent->primary != DB_NONE &&
           parent->primary == fk->parent_columns[0];
}

/* A temporal key references a WITHOUT OVERLAPS key on the same columns:
 * its period is the parent's. */
static db_unique_t *temporal_unique(const db_foreign_key_t *fk, const db_table_t *parent)
{
    db_unique_t *u;
    size_t i, j, k;
    for (i = 0; i < ds_vec_size(&parent->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&parent->uniques, i);
        if (u->count != fk->count || !u->overlaps || u->exclusion) continue;
        for (j = 0; j < u->count; j++) {
            for (k = 0; k < fk->count && fk->parent_columns[k] != u->columns[j]; k++) {}
            if (k == fk->count) break;
        }
        if (j == u->count) return u;
    }
    return NULL;
}

static db_unique_t *referenced_key(const db_foreign_key_t *fk, const db_table_t *parent)
{
    return fk->temporal ? temporal_unique(fk, parent) : referenced_unique(fk, parent);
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
            if (fk->parent == t && !is_primary(fk, t) && referenced_key(fk, t) == u) return 1;
        }
    }
    return 0;
}

/* Does a constraint reference the table's INTEGER key, with no UNIQUE on
 * its column to take over? */
int db_primary_referenced(db_t *db, const db_table_t *t)
{
    size_t cursor, i;
    const void *key;
    void *value;
    db_table_t *child;
    db_foreign_key_t *fk;
    if (!db->foreign_keys || t->primary == DB_NONE) return 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        child = *(db_table_t **)value;
        for (i = 0; i < ds_vec_size(&child->foreign_keys); i++) {
            fk = fk_at(child, i);
            if (fk->parent == t && is_primary(fk, t) && !referenced_unique(fk, t)) return 1;
        }
    }
    return 0;
}

/* The first foreign key that needs a key of t: u, or with u NULL the
 * INTEGER primary key, as db_unique_referenced and db_primary_referenced
 * judge; 0 when none does. */
int db_key_dependent(db_t *db, const db_table_t *t, const db_unique_t *u, db_table_t **child, size_t *index)
{
    size_t cursor, i;
    const void *key;
    void *value;
    db_table_t *other;
    db_foreign_key_t *fk;
    if (!db->foreign_keys) return 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        other = *(db_table_t **)value;
        for (i = 0; i < ds_vec_size(&other->foreign_keys); i++) {
            fk = fk_at(other, i);
            if (fk->parent != t) continue;
            if (u ? is_primary(fk, t) || referenced_key(fk, t) != u : !is_primary(fk, t) || referenced_unique(fk, t))
                continue;
            *child = other;
            *index = i;
            return 1;
        }
    }
    return 0;
}

const char *db_foreign_key_target(const db_foreign_key_t *fk)
{
    db_unique_t *u;
    if (!fk->parent || is_primary(fk, fk->parent)) return NULL;
    u = referenced_key(fk, fk->parent);
    return u ? u->name : NULL;
}

/* The 1-based place of the j-th referenced column in the referenced key. */
size_t db_foreign_key_position(const db_foreign_key_t *fk, size_t j)
{
    db_unique_t *u;
    size_t k;
    if (!fk->parent || is_primary(fk, fk->parent)) return 1;
    u = referenced_key(fk, fk->parent);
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
    if (fk->temporal) {
        /* Both periods: DATE with DATE or TIMESTAMP, like keys. */
        if (!t->period_name || !parent->period_name)
            return db_fail(db, code, offset, "a PERIOD foreign key joins two tables with periods");
        child_col = (db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, t->period_start);
        parent_col = (db_column_t *)ds_vec_at(&parent->columns, parent->period_start);
        if (key_class(child_col->type) != key_class(parent_col->type))
            return db_fail(db, code, offset, "the periods of a PERIOD foreign key have incompatible types");
        if (!temporal_unique(fk, parent))
            return db_fail(db, code, offset, "referenced columns are not a WITHOUT OVERLAPS key");
    } else if (!is_primary(fk, parent) && !referenced_unique(fk, parent)) {
        db_unique_t *u;
        char message[160];
        if ((u = matching_unique(fk, parent, 1)) != NULL) {
            sprintf(message, "cannot use a deferrable %s for referenced table \"%.63s\"",
                    u->primary ? "primary key" : "unique constraint", db_bare_name(parent->name));
            return db_fail_state(db, "55000", code, offset, message);
        }
        return db_fail(db, code, offset, "referenced columns are not a PRIMARY KEY or UNIQUE constraint");
    }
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
            if (!found) {
                /* PostgreSQL's words for a missing relation. */
                char message[96];
                sprintf(message, "relation \"%.63s\" does not exist", db_bare_name(def->parent));
                return db_fail_state(db, "42P01", DB_NOT_FOUND, def->offset, message);
            }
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
        fk->temporal = def->period != NULL;
        status = DB_OK;
        if (def->period && (!t->period_name || strcmp(def->period, t->period_name)))
            status = db_fail(db, DB_NOT_FOUND, def->offset, "PERIOD names the table's period");
        else if (def->parent_period && (!parent->period_name || strcmp(def->parent_period, parent->period_name)))
            status = db_fail(db, DB_NOT_FOUND, def->offset, "PERIOD names the referenced table's period");
        else if (!def->parent_count) {
            db_unique_t *key;
            key = db_unique_primary(parent);
            if (!db_has_primary(parent) || (key && !key->overlaps != !fk->temporal))
                status = db_fail(db, DB_CONSTRAINT, def->offset,
                                 !key ? "referenced table has no primary key" :
                                 fk->temporal ? "a PERIOD foreign key references a WITHOUT OVERLAPS key" :
                                 "a foreign key cannot reference a WITHOUT OVERLAPS key");
            else if (fk->temporal && !key)
                status = db_fail(db, DB_CONSTRAINT, def->offset, "a PERIOD foreign key references a WITHOUT OVERLAPS key");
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
    fk->temporal = (deferral >> 2) & 1;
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
    int deferred;
    if (!fk->deferrable || !db->transaction) return 0;
    return db_constraint_mode(db, fk, &deferred) ? deferred : fk->initially_deferred;
}

/* The mode the open transaction's latest SET CONSTRAINTS naming the
 * constraint, or ALL, gave it: 0 when none did. The modes belong to the
 * transaction (they park with it, session.c), and ROLLBACK TO a
 * savepoint takes back those set after it, as PostgreSQL's do. */
int db_constraint_mode(const db_t *db, const void *constraint, int *deferred)
{
    size_t i;
    for (i = ds_vec_size((ds_vec_t *)&db->constraint_modes); i-- > 0;) {
        const db_constraint_mode_t *m;
        m = (const db_constraint_mode_t *)ds_vec_at((ds_vec_t *)&db->constraint_modes, i);
        if (!m->constraint || m->constraint == constraint) {
            *deferred = m->deferred;
            return 1;
        }
    }
    return 0;
}

/* A transaction begins or ends: no SET CONSTRAINTS. */
void db_constraint_modes_end(db_t *db)
{
    ds_vec_clear(&db->constraint_modes);
}

static db_status_t set_mode(db_t *db, const void *constraint, int deferred)
{
    db_constraint_mode_t m;
    m.constraint = constraint;
    m.deferred = deferred;
    if (!constraint) {
        /* ALL: what was set since the last savepoint no longer counts. */
        size_t keep;
        keep = ds_vec_size(&db->savepoints) ?
               ((db_savepoint_t *)ds_vec_at(&db->savepoints, ds_vec_size(&db->savepoints) - 1))->mode_count : 0;
        if (keep < ds_vec_size(&db->constraint_modes)) ds_vec_resize(&db->constraint_modes, keep, NULL);
    }
    return ds_vec_push(&db->constraint_modes, &m) == DS_OK ? DB_OK : db_alloc_error(db);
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

/* Does one of t's constraints reference periods of time (T181)? */
int db_temporal_child(const db_table_t *t)
{
    size_t i;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->foreign_keys); i++)
        if (fk_at(t, i)->temporal) return 1;
    return 0;
}

/* PostgreSQL's 23503 for a child row without its parent: the child
 * table's, Key (...)=(...) is not present in the parent's (key, the
 * row's referencing values, NULL for no detail). */
static db_status_t child_violation(db_t *db, const db_foreign_key_t *fk, const db_table_t *child,
                                   const db_value_t *key)
{
    char message[192], detail[192];
    if (child) sprintf(message, "insert or update on table \"%.63s\" violates foreign key constraint \"%.63s\"",
                       db_bare_name(child->name), fk->name);
    else sprintf(message, "insert or update violates foreign key constraint \"%.63s\"", fk->name);
    detail[0] = '\0';
    if (child && key && fk->parent) {
        db_key_detail(db, child, fk->columns, fk->count, NULL, key, detail, sizeof(detail) - 100);
        if (detail[0])
            sprintf(detail + strlen(detail), " is not present in table \"%.63s\".", db_bare_name(fk->parent->name));
    }
    return db_violation(db, "23503", message, fk->name, child, NULL, detail[0] ? detail : NULL);
}

/* ... and for a parent row still referenced: Key (...)=(...) is still
 * referenced from table "child". */
static db_status_t parent_violation(db_t *db, const db_foreign_key_t *fk, const db_table_t *child,
                                    const db_value_t *key)
{
    char message[192], detail[192];
    sprintf(message, "update or delete on table \"%.40s\" violates foreign key constraint \"%.63s\" on table "
            "\"%.40s\"", fk->parent ? db_bare_name(fk->parent->name) : "", fk->name, db_bare_name(child->name));
    detail[0] = '\0';
    if (key && fk->parent) {
        db_key_detail(db, fk->parent, fk->parent_columns, fk->count, NULL, key, detail, sizeof(detail) - 100);
        if (detail[0])
            sprintf(detail + strlen(detail), " is still referenced from table \"%.63s\".", db_bare_name(child->name));
    }
    return db_violation(db, "23503", message, fk->name, child, NULL, detail[0] ? detail : NULL);
}

/* Which constraints a check pass covers: at a statement's end the
 * immediate ones; at COMMIT or SET CONSTRAINTS ... IMMEDIATE the deferred
 * ones, or one of them. */
typedef struct check_scope {
    int deferred;
    const db_foreign_key_t *only;
    /* Parent rows locked FOR KEY SHARE (db_key_share): 0 none (a check
     * of a transaction back from parked), 1 waits for another's
     * conflicting lock, 2 also keeps the lock; the row locked last. */
    int lock;
    const db_table_t *last_table;
    size_t last_position;
} check_scope_t;

/* How a check pass locks: nothing without sessions (nothing parks);
 * kept while the open transaction may park, for one that goes on. */
static int lock_level(db_t *db, int goes_on)
{
    if (!db->session_serial) return 0;
    return goes_on && db->transaction && db_txn_parkable(db) ? 2 : 1;
}

static void scope_init(check_scope_t *scope, int deferred, const db_foreign_key_t *only, int lock)
{
    scope->deferred = deferred;
    scope->only = only;
    scope->lock = lock;
    scope->last_table = NULL;
    scope->last_position = 0;
}

static int in_scope(const db_t *db, const check_scope_t *scope, const db_foreign_key_t *fk)
{
    if (scope->only) return fk == scope->only;
    return db_foreign_key_deferred(db, fk) == scope->deferred;
}

static void tag_parent_keys(const db_foreign_key_t *fk, db_value_t *key);

/* Keep snapshot visibility, but never accept a parent that disappeared
 * or no longer has this key. An unrelated change to its payload is fine.
 * A replacement in a different slot requires a transaction retry. The
 * parent row is locked FOR KEY SHARE, as PostgreSQL's check does: it
 * waits for a parked transaction that deleted the row or changed its key,
 * and a later deletion waits for this transaction. */
static db_status_t check_parent(db_t *db, const db_table_t *child, const db_foreign_key_t *fk, db_value_t *key,
                                check_scope_t *scope)
{
    const size_t *pos;
    const db_edit_t *edit;
    db_value_t latest[DB_MAX_COLUMNS];
    pos = parent_slot(fk, key);
    if (!pos) return child_violation(db, fk, child, key);
    if (scope->lock && (scope->last_table != fk->parent || scope->last_position != *pos)) {
        db_status_t status;
        status = db_key_share(db, fk->parent, *pos, scope->lock == 2);
        if (status != DB_OK) return status;
        scope->last_table = fk->parent;
        scope->last_position = *pos;
    }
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

/* ---- temporal keys --------------------------------------------------------- */

/* A parent row's period, for the asked key it belongs to. */
typedef struct span {
    size_t group, pos;
    db_value_t start, end;
} span_t;

static int span_order(const void *a, const void *b)
{
    const span_t *x, *y;
    int c;
    x = (const span_t *)a;
    y = (const span_t *)b;
    if (x->group != y->group) return x->group < y->group ? -1 : 1;
    c = db_compare_values(&x->start, &y->start);
    if (c) return c;
    return (x->pos > y->pos) - (x->pos < y->pos);
}

/* A snapshot transaction leans on the parent rows it saw: one that
 * another transaction has since removed, rekeyed or given another period
 * means a retry, as for an ordinary key. */
static db_status_t span_still_there(db_t *db, const db_foreign_key_t *fk, const span_t *span)
{
    const db_edit_t *edit;
    const db_table_t *parent;
    db_value_t key[DB_MAX_COLUMNS], latest[DB_MAX_COLUMNS];
    parent = fk->parent;
    edit = db_snapshot_last_edit(db, parent, span->pos);
    if (!edit) return DB_OK;
    if (edit->after && edit->before && row_key(fk, edit->before, 0, key) > 0 &&
        row_key(fk, edit->after, 0, latest) > 0) {
        tag_parent_keys(fk, key);
        tag_parent_keys(fk, latest);
        if (same_key(fk, key, latest) &&
            !db_compare_values(&edit->after[parent->period_start], &span->start) &&
            !db_compare_values(&edit->after[parent->period_end], &span->end)) return DB_OK;
    }
    return db_fail_state(db, "40001", DB_CONSTRAINT, 0,
                         "could not serialize foreign key check: referenced period changed after snapshot");
}

/* Temporal keys (T181's PERIOD): each child row's period [start, end)
 * must lie within the union of the periods of the parent rows with its
 * key. The asked rows stay in memory meanwhile; their keys are chained in
 * a map, then one pass over the parent collects the periods of those keys
 * alone, as WITHOUT OVERLAPS checks do (unique.c). A gap fails the
 * child's insert or update, or, from the parent's side, its change. */
static db_status_t check_periods(db_t *db, const db_foreign_key_t *fk, const db_table_t *child,
                                 const db_value_t *const *rows, size_t count, int parent_side)
{
    db_map_t groups;
    db_row_holder_t held;
    db_value_t key[DB_MAX_COLUMNS], cursor;
    const db_value_t *row;
    const db_table_t *parent;
    ds_vec_t spans;
    span_t span, *all;
    size_t width, i, k, n, groups_count, *group, *first, *ask_group;
    db_status_t status;
    bool inserted;
    int covered;
    if (!count) return DB_OK;
    parent = fk->parent;
    width = fk->count;
    status = db_tuple_map_db(db, &groups, &width, sizeof(size_t), DB_MAP_ROLE_OTHER);
    if (status != DB_OK) return status;
    ask_group = (size_t *)db_alloc(db, count * sizeof(size_t));
    if (!ask_group) {
        db_map_destroy(&groups);
        return db_alloc_error(db);
    }
    groups_count = 0;
    for (i = 0; status == DB_OK && i < count; i++) {
        ask_group[i] = DB_NONE;
        if (row_key(fk, rows[i], 1, key) <= 0) continue;
        tag_parent_keys(fk, key);
        group = (size_t *)db_map_emplace(&groups, key, &inserted);
        if (!group) { status = db_alloc_error(db); break; }
        if (inserted) *group = groups_count++;
        ask_group[i] = *group;
    }
    memset(&held, 0, sizeof(held));
    ds_vec_init(&spans, sizeof(span_t), &db->context);
    for (k = 0; status == DB_OK && groups_count && k < ds_vec_size((ds_vec_t *)&parent->rows); k++) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        row = db_row_peek(db, (db_table_t *)parent, db_slot((db_table_t *)parent, k), &held);
        if (!row || row_key(fk, row, 0, key) <= 0) continue;
        tag_parent_keys(fk, key);
        group = (size_t *)db_map_get(&groups, key);
        if (!group) continue;
        span.group = *group;
        span.pos = k;
        span.start = row[parent->period_start];
        span.end = row[parent->period_end];
        if (span.start.type == DB_NULL || span.end.type == DB_NULL) continue;
        if (ds_vec_push(&spans, &span) != DS_OK) status = db_alloc_error(db);
    }
    db_row_holder_release(db, &held);
    if (status == DB_OK) status = db_row_fault_check(db);
    n = ds_vec_size(&spans);
    all = n ? (span_t *)ds_vec_at(&spans, 0) : NULL;
    if (n > 1) qsort(all, n, sizeof(span_t), span_order);
    /* first[g] .. first[g + 1]: group g's periods, by start. */
    first = NULL;
    if (status == DB_OK) {
        first = (size_t *)db_calloc(db, groups_count + 1, sizeof(size_t));
        if (!first) status = db_alloc_error(db);
    }
    if (status == DB_OK) {
        for (k = 0; k < n; k++) first[all[k].group + 1]++;
        for (k = 0; k < groups_count; k++) first[k + 1] += first[k];
    }
    for (i = 0; status == DB_OK && i < count; i++) {
        const db_value_t *start, *end;
        if (ask_group[i] == DB_NONE) continue;
        start = &rows[i][child->period_start];
        end = &rows[i][child->period_end];
        if (start->type == DB_NULL || end->type == DB_NULL || db_compare_values(start, end) >= 0) continue;
        cursor = *start;
        covered = 0;
        for (k = first[ask_group[i]]; status == DB_OK && k < first[ask_group[i] + 1]; k++) {
            if (db_compare_values(&all[k].end, &cursor) <= 0) continue;
            if (db_compare_values(&all[k].start, &cursor) > 0) break;
            if (db->hidden) status = span_still_there(db, fk, &all[k]);
            cursor = all[k].end;
            if (db_compare_values(&cursor, end) >= 0) { covered = 1; break; }
        }
        if (status == DB_OK && !covered)
            status = parent_side ? parent_violation(db, fk, child, NULL) : child_violation(db, fk, child, NULL);
    }
    db_free(db, first);
    ds_vec_destroy(&spans);
    db_free(db, ask_group);
    db_map_destroy(&groups);
    return status;
}

/* Rows a check pass asks of temporal keys, checked together at its end. */
typedef struct period_ask {
    const db_foreign_key_t *fk;
    const db_table_t *child;
    const db_value_t *row;
} period_ask_t;

static db_status_t check_period_asks(db_t *db, ds_vec_t *asks)
{
    const db_value_t **rows;
    period_ask_t *a, *b;
    size_t i, j, n, total;
    db_status_t status;
    total = ds_vec_size(asks);
    if (!total) return DB_OK;
    rows = (const db_value_t **)db_alloc(db, total * sizeof(*rows));
    if (!rows) return db_alloc_error(db);
    status = DB_OK;
    for (i = 0; status == DB_OK && i < total; i++) {
        a = (period_ask_t *)ds_vec_at(asks, i);
        if (!a->fk) continue;
        n = 0;
        for (j = i; j < total; j++) {
            b = (period_ask_t *)ds_vec_at(asks, j);
            if (b->fk != a->fk) continue;
            rows[n++] = b->row;
            if (j > i) b->fk = NULL;
        }
        status = check_periods(db, a->fk, a->child, rows, n, 0);
    }
    db_free(db, rows);
    return status;
}

/* A new or changed child row must have its parent. Rows that an action
 * set to a default value are checked here too, so every changed row is.
 * A temporal key's rows join `asks`, checked together afterwards. */
static db_status_t check_child_row(db_t *db, db_table_t *t, const db_value_t *row, check_scope_t *scope,
                                   ds_vec_t *asks)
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
        if (state && fk->temporal) {
            period_ask_t ask;
            ask.fk = fk;
            ask.child = t;
            ask.row = row;
            if (ds_vec_push(asks, &ask) != DS_OK) return db_alloc_error(db);
        } else if (state) {
            db_status_t status;
            status = check_parent(db, t, fk, key, scope);
            if (status != DB_OK) return status;
        }
    }
    return DB_OK;
}

/* Every stored row of a temporal key's child, against its parents. */
static db_status_t validate_periods(db_t *db, db_table_t *t, const db_foreign_key_t *fk)
{
    const db_value_t **rows;
    db_value_t key[DB_MAX_COLUMNS];
    size_t pos, n;
    db_status_t status;
    int state;
    rows = (const db_value_t **)db_alloc(db, (ds_vec_size(&t->rows) + 1) * sizeof(*rows));
    if (!rows) return db_alloc_error(db);
    n = 0;
    status = DB_OK;
    for (pos = 0; status == DB_OK && pos < ds_vec_size(&t->rows); pos++) {
        const db_value_t *row;
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        /* Evicted rows come back: their cells must last the check. */
        row = db_row_get(db, t, db_slot(t, pos));
        if (!row) continue;
        state = row_key(fk, row, 1, key);
        if (state < 0) {
            char message[160];
            sprintf(message, "MATCH FULL foreign key %.63s is partly NULL", fk->name);
            status = db_fail(db, DB_CONSTRAINT, 0, message);
        } else if (state) rows[n++] = row;
    }
    if (status == DB_OK) status = db_row_fault_check(db);
    if (status == DB_OK) status = check_periods(db, fk, t, rows, n, 0);
    db_free(db, rows);
    return status;
}

static db_status_t validate_rows(db_t *db, db_table_t *t, const db_foreign_key_t *fk, db_row_holder_t *held)
{
    db_row_slot_t *slot;
    db_value_t key[DB_MAX_COLUMNS];
    size_t pos;
    int state;
    if (fk->temporal) return validate_periods(db, t, fk);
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
        if (state && !parent_slot(fk, key)) return child_violation(db, fk, t, key);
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
        if (fk->temporal) {
            db_status_t status;
            status = validate_periods(db, t, fk);
            if (status == DB_CONSTRAINT) status = db_fail(db, DB_CORRUPT, 0, "stored row violates a foreign key");
            if (status != DB_OK) { db_row_holder_release(db, &held); return status; }
            continue;
        }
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
    int lock;                      /* As check_scope_t's: a referencing row's wait. */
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
    db_value_t values[DB_MAX_COLUMNS], computed[DB_MAX_COLUMNS], *row;
    db_column_t *col;
    size_t i, j, width;
    db_status_t status;
    width = ds_vec_size(&child->columns);
    memcpy(values, before, width * sizeof(*values));
    status = DB_OK;
    for (j = 0; j < fk->count; j++) {
        col = (db_column_t *)ds_vec_at(&child->columns, fk->columns[j]);
        db_value_clear(&computed[j]);
        if (action == REF_CASCADE) values[fk->columns[j]] = new_key[j];
        else if (action == REF_SET_DEFAULT && col->has_default && !col->clock_default)
            values[fk->columns[j]] = col->default_value;
        else if (action == REF_SET_DEFAULT && db_expression_default(col) && status == DB_OK) {
            /* now() + interval '1 day' and its kin: computed for the row. */
            status = db_default_text_value(db, child->name, col, &computed[j]);
            values[fk->columns[j]] = computed[j];
        } else db_value_clear(&values[fk->columns[j]]);
    }
    row = status == DB_OK ? (db_value_t *)db_calloc(db, width, sizeof(*row)) : NULL;
    if (!row && status == DB_OK) status = db_alloc_error(db);
    for (i = 0; status == DB_OK && i < width; i++) {
        status = db_copy_cell(db, (db_column_t *)ds_vec_at(&child->columns, i), &values[i], &row[i]);
        if (status != DB_OK) db_row_destroy(db, row, width);
    }
    for (j = 0; j < fk->count; j++) db_value_release(db, &computed[j]);
    if (status != DB_OK) return status;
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

static unsigned long pointer_hash(const void *key, void *user)
{
    unsigned long h;
    (void)user;
    h = (unsigned long)(size_t)*(const void *const *)key * 0x9E3779B1UL;
    h ^= h >> 15;
    return (h * 0x2C1B3C6DUL) & 0xFFFFFFFFUL;
}

static bool pointer_equal(const void *a, const void *b, void *user)
{
    (void)user;
    return *(const void *const *)a == *(const void *const *)b;
}

/* A parent-side action cannot silently miss a newly referencing row or
 * cascade into a version this snapshot cannot see. Match after-images
 * against the very same map as the action. The commits are read newest
 * first: a version a later change replaced (an intermediate one) is not
 * there any more, and does not count, as PostgreSQL's check of the latest
 * rows would not see it. A row that references a removed key fails NO
 * ACTION and RESTRICT as a violation (PostgreSQL's check finds it among
 * the latest rows), and an action that would change it with 40001.
 * Retained rows are pinned. */
static db_status_t check_new_children(db_t *db, const db_table_t *child, const db_foreign_key_t *fk,
                                      const db_map_t *removed, int action)
{
    const ds_vec_t *journal;
    db_value_t key[DB_MAX_COLUMNS];
    db_map_t replaced;
    size_t i, j, k;
    db_status_t status;
    if (db_map_init_spec(&replaced, DB_MAP_SPEC(DB_MAP_SWISS, 0, 0, 0), sizeof(const void *), 0, pointer_hash,
                         pointer_equal, NULL, &db->context) != DS_OK)
        return db_alloc_error(db);
    status = DB_OK;
    for (i = 0; status == DB_OK && (journal = db_snapshot_journal(db, i)) != NULL; i++)
        for (j = ds_vec_size((ds_vec_t *)journal); status == DB_OK && j-- > 0;) {
            const db_change_t *entry;
            entry = (const db_change_t *)ds_vec_at((ds_vec_t *)journal, j);
            if (entry->table != child) continue;
            for (k = 0; status == DB_OK && entry->kind != ST_DELETE && k < ds_vec_size((ds_vec_t *)&entry->items);
                 k++) {
                const db_value_t *row;
                const void *item;
                if (DB_INTERRUPTED(db)) {
                    status = DB_CANCELLED;
                    break;
                }
                item = ds_vec_at((ds_vec_t *)&entry->items, k);
                row = entry->kind == ST_INSERT ? *(db_value_t *const *)item : ((const db_edit_t *)item)->after;
                if (!row || db_map_contains(&replaced, &row) || row_key(fk, row, 1, key) <= 0) continue;
                tag_parent_keys(fk, key);
                if (!db_map_contains(removed, key)) continue;
                if (action == REF_NO_ACTION || action == REF_RESTRICT) status = parent_violation(db, fk, child, key);
                else
                    status = db_fail_state(db, "40001", DB_CONSTRAINT, 0,
                                           "could not serialize foreign key action: child changed after snapshot");
            }
            /* The versions this change replaced: older ones, read later. */
            for (k = 0; status == DB_OK && entry->kind != ST_INSERT && k < ds_vec_size((ds_vec_t *)&entry->items);
                 k++) {
                const db_value_t *before;
                before = ((const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, k))->before;
                if (before && db_map_insert(&replaced, &before, NULL) == DS_ERR_ALLOC) status = db_alloc_error(db);
            }
        }
    db_map_destroy(&replaced);
    return status;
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
    ds_vec_t asked;
    size_t width, pos, r, *hit, columns, *candidates, candidate_count, at, end;
    ds_status_t rc;
    db_status_t status;
    int scan;
    /* A table whose change is under way takes no action's change of its
     * rows (check_execution's rule), but its own reference's. */
    if (child->changing && fk->parent != child &&
        (action == REF_CASCADE || action == REF_SET_NULL || action == REF_SET_DEFAULT)) {
        char message[160];
        sprintf(message, "table \"%.63s\" is being changed by the statement that runs this one (an AFTER "
                "trigger can change it)", db_bare_name(child->name));
        return db_fail_state(db, "27000", DB_STATE, 0, message);
    }
    memset(&held, 0, sizeof(held));
    ds_vec_init(&asked, sizeof(const db_value_t *), &db->context);
    columns = fk->count;
    status = db_tuple_map_db(db, &removed, &columns, sizeof(size_t), DB_MAP_ROLE_OTHER);
    if (status != DB_OK) { ds_vec_destroy(&asked); return status; }
    if (db_map_reserve(&removed, count) != DS_OK) {
        db_map_destroy(&removed);
        ds_vec_destroy(&asked);
        return db_alloc_error(db);
    }
    for (r = 0; r < count; r++) {
        db_value_t tagged[DB_MAX_COLUMNS];
        memcpy(tagged, keys + 2 * r * fk->count, fk->count * sizeof(*tagged));
        tag_parent_keys(fk, tagged);
        rc = db_map_insert(&removed, tagged, &r);
        if (rc != DS_OK && rc != DS_EXISTS) {
            db_map_destroy(&removed);
            ds_vec_destroy(&asked);
            return db_alloc_error(db);
        }
    }
    if (db->hidden) {
        status = check_new_children(db, child, fk, &removed, action);
        if (status != DB_OK) {
            db_map_destroy(&removed);
            ds_vec_destroy(&asked);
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
        if (fk->temporal) {
            /* The child may still lie within what is left of its parents. */
            const db_value_t *kept;
            kept = db_row_get(db, child, slot);
            if (kept && ds_vec_push(&asked, &kept) != DS_OK) status = db_alloc_error(db);
            continue;
        }
        if (action == REF_NO_ACTION || action == REF_RESTRICT) {
            /* A row another transaction is deleting, or moving to another
             * key, may yet go: wait for it, as PostgreSQL's check does. */
            if (cache->lock) {
                status = db_key_share(db, child, pos, 0);
                if (status != DB_OK) break;
            }
            status = parent_violation(db, fk, child, key);
            break;
        }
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
    if (status == DB_OK && ds_vec_size(&asked))
        status = check_periods(db, fk, child, (const db_value_t *const *)ds_vec_data(&asked), ds_vec_size(&asked), 1);
    ds_vec_destroy(&asked);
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

/* An UPDATE kept a row's period as it was. */
static int same_period(const db_table_t *t, const db_edit_t *edit)
{
    return edit->after && !db_compare_values(&edit->before[t->period_start], &edit->after[t->period_start]) &&
           !db_compare_values(&edit->before[t->period_end], &edit->after[t->period_end]);
}

/* Parent keys that the journal entries [start, end) removed through one
 * constraint: keys of deleted rows, or keys an UPDATE changed. In the
 * final pass (NO ACTION) a key that the parent holds again is not gone.
 * A temporal key's parent also loses time when a period shrinks: its
 * children are checked again against what remains. */
static db_status_t parent_changes_as(db_t *db, const fk_ref_t *ref, size_t start, size_t end, int deleting,
                                     int final, rules_cache_t *cache, int action);

static db_status_t parent_changes(db_t *db, const fk_ref_t *ref, size_t start, size_t end, int deleting,
                                  int final, rules_cache_t *cache)
{
    return parent_changes_as(db, ref, start, end, deleting, final, cache,
                             deleting ? ref->fk->on_delete : ref->fk->on_update);
}

/* action: what to do with the children of the keys gone, REF_NO_ACTION
 * to find that there are none. */
static db_status_t parent_changes_as(db_t *db, const fk_ref_t *ref, size_t start, size_t end, int deleting,
                                     int final, rules_cache_t *cache, int action)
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
                if (state > 0 && same_key(fk, old, fresh) && (!fk->temporal || same_period(fk->parent, edit))) continue;
            }
            if (final && !fk->temporal && parent_slot(fk, old)) continue;
            count++;
        }
    }
    status = count ? act_on_child(db, ref->child, fk, keys, count, deleting, action, cache) : DB_OK;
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

/* Every row the journal entries from mark inserted or changed in a child
 * table has its parent (in scope). */
static db_status_t child_checks(db_t *db, size_t mark, check_scope_t *scope)
{
    db_change_t *entry;
    db_edit_t *edit;
    db_row_slot_t *slot;
    db_table_t *t;
    ds_vec_t asks;
    size_t i, j, end;
    db_status_t status;
    end = ds_vec_size(&db->journal);
    status = DB_OK;
    ds_vec_init(&asks, sizeof(period_ask_t), &db->context);
    for (i = mark; status == DB_OK && i < end; i++) {
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        t = entry->table;
        if (!t || t->detached || !ds_vec_size(&t->foreign_keys)) continue;
        if (entry->kind == ST_INSERT) {
            for (j = 0; status == DB_OK && j < entry->count && entry->first + j < ds_vec_size(&t->rows); j++) {
                /* The transaction's own rows: never evicted (evict.c). */
                slot = db_slot(t, entry->first + j);
                if (slot->stored) status = check_child_row(db, t, slot->stored, scope, &asks);
            }
        } else if (entry->kind == ST_UPDATE) {
            for (j = 0; status == DB_OK && j < ds_vec_size(&entry->items); j++) {
                edit = (db_edit_t *)ds_vec_at(&entry->items, j);
                if (edit->after && db_slot(t, edit->position)->stored == edit->after)
                    status = check_child_row(db, t, edit->after, scope, &asks);
            }
        }
    }
    if (status == DB_OK) status = check_period_asks(db, &asks);
    ds_vec_destroy(&asks);
    return status;
}

static db_status_t final_checks(db_t *db, ds_vec_t *refs, size_t mark, rules_cache_t *cache,
                                check_scope_t *scope)
{
    fk_ref_t *ref;
    size_t i, end;
    db_status_t status;
    end = ds_vec_size(&db->journal);
    status = child_checks(db, mark, scope);
    for (i = 0; status == DB_OK && i < ds_vec_size(refs); i++) {
        ref = (fk_ref_t *)ds_vec_at(refs, i);
        if (!in_scope(db, scope, ref->fk)) continue;
        if (ref->fk->on_delete == REF_NO_ACTION) status = parent_changes(db, ref, mark, end, 1, 1, cache);
        if (status == DB_OK && ref->fk->on_update == REF_NO_ACTION)
            status = parent_changes(db, ref, mark, end, 0, 1, cache);
    }
    return status;
}

/* A READ COMMITTED transaction back from parked (concurrency.c): its
 * changes are in the tables again beside what others committed while it
 * waited, and its immediate foreign keys must still hold. Each row it
 * inserted or changed has its parent, and no row references a parent key
 * it took away, whatever that key's action (an action ran over the
 * children there were then, not over those committed since). A failure
 * (DB_CONSTRAINT) dooms the transaction. */
db_status_t db_references_hold(db_t *db)
{
    ds_vec_t refs;
    rules_cache_t cache;
    check_scope_t scope;
    fk_ref_t *ref;
    size_t i, end;
    db_status_t status;
    if (!db->foreign_keys) return DB_OK;
    ds_vec_init(&refs, sizeof(fk_ref_t), &db->context);
    ds_vec_init(&cache.tables, sizeof(db_table_t *), &db->context);
    ds_vec_init(&cache.rules, sizeof(db_stmt_t *), &db->context);
    cache.lock = 0;
    scope_init(&scope, 0, NULL, 0);
    end = ds_vec_size(&db->journal);
    status = gather(db, &refs);
    if (status == DB_OK) status = child_checks(db, 0, &scope);
    for (i = 0; status == DB_OK && i < ds_vec_size(&refs); i++) {
        ref = (fk_ref_t *)ds_vec_at(&refs, i);
        if (!in_scope(db, &scope, ref->fk)) continue;
        status = parent_changes_as(db, ref, 0, end, 1, 1, &cache, REF_NO_ACTION);
        if (status == DB_OK) status = parent_changes_as(db, ref, 0, end, 0, 1, &cache, REF_NO_ACTION);
    }
    for (i = 0; i < ds_vec_size(&cache.rules); i++) db_finalize(*(db_stmt_t **)ds_vec_at(&cache.rules, i));
    ds_vec_destroy(&cache.tables);
    ds_vec_destroy(&cache.rules);
    ds_vec_destroy(&refs);
    return status;
}

/* COMMIT, or SET CONSTRAINTS ... IMMEDIATE for `only`: the deferred
 * constraints must hold for every change of the transaction, deferrable
 * UNIQUE keys' too at COMMIT. */
db_status_t db_check_deferred(db_t *db, const db_foreign_key_t *only)
{
    ds_vec_t refs;
    rules_cache_t cache;
    check_scope_t scope;
    fk_ref_t *ref;
    size_t i;
    int any;
    db_status_t status;
    if (!only) {
        status = db_unique_pending(db, 0, 1, NULL);
        if (status != DB_OK) return status;
    }
    if (!db->foreign_keys || !db->transaction) return DB_OK;
    ds_vec_init(&refs, sizeof(fk_ref_t), &db->context);
    ds_vec_init(&cache.tables, sizeof(db_table_t *), &db->context);
    ds_vec_init(&cache.rules, sizeof(db_stmt_t *), &db->context);
    status = gather(db, &refs);
    for (i = any = 0; status == DB_OK && i < ds_vec_size(&refs); i++) {
        ref = (fk_ref_t *)ds_vec_at(&refs, i);
        if (only ? ref->fk == only : db_foreign_key_deferred(db, ref->fk)) any = 1;
    }
    /* SET CONSTRAINTS ... IMMEDIATE goes on; COMMIT ends the locks. */
    scope_init(&scope, 1, only, lock_level(db, only != NULL));
    cache.lock = scope.lock;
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

static int named_in(const db_stmt_t *s, const char *name)
{
    size_t n;
    if (!ds_vec_size((ds_vec_t *)&s->check_defs)) return 1;
    for (n = 0; n < ds_vec_size((ds_vec_t *)&s->check_defs); n++)
        if (!strcmp(name, ((db_check_def_t *)ds_vec_at((ds_vec_t *)&s->check_defs, n))->name)) return 1;
    return 0;
}

static db_status_t not_deferrable(db_t *db, const db_check_def_t *name)
{
    char message[120];
    sprintf(message, "constraint \"%.63s\" is not deferrable", name->name);
    return db_fail_state(db, "42809", DB_CONSTRAINT, name->offset, message);
}

/* SET CONSTRAINTS {ALL | name, ...} {DEFERRED | IMMEDIATE}: foreign keys,
 * assertions and UNIQUE and PRIMARY KEY constraints. Making a deferred
 * constraint immediate checks it at once; a violation leaves every mode
 * as it was. */
db_status_t db_set_constraints(db_stmt_t *s)
{
    db_t *db;
    size_t cursor, i, n, found;
    const void *key;
    void *value;
    db_table_t *t;
    db_foreign_key_t *fk;
    db_unique_t *u;
    db_check_def_t *name;
    db_status_t status;
    int pass;
    char message[120];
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
                if (!fk->deferrable) return not_deferrable(db, name);
                found = 1;
            }
            for (i = 0; i < ds_vec_size(&t->uniques); i++) {
                u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
                if (u->index || strcmp(u->name, name->name)) continue;
                if (!u->deferrable) return not_deferrable(db, name);
                found = 1;
            }
            if (t->primary != DB_NONE && !t->view_text) {
                char primary[80];
                db_primary_name(t, primary);
                if (!strcmp(primary, name->name)) return not_deferrable(db, name);
            }
            if (db_is_assertion(t) && !strcmp(t->name, name->name)) {
                if (!assertion_deferrable(t)) return not_deferrable(db, name);
                found = 1;
            }
        }
        if (!found) {
            sprintf(message, "constraint \"%.63s\" does not exist", name->name);
            return db_fail_state(db, "42704", DB_NOT_FOUND, name->offset, message);
        }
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
                } else if (ds_vec_size(&s->check_defs)) {
                    status = set_mode(db, fk, s->constraints_deferred);
                    if (status != DB_OK) return status;
                }
            }
            for (i = 0; i < ds_vec_size(&t->uniques); i++) {
                u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
                if (!u->deferrable || !named_in(s, u->name)) continue;
                if (pass == 0) {
                    if (!db_unique_deferred(db, u)) continue;
                    status = db_unique_pending(db, 0, 2, u);
                    if (status != DB_OK) return status;
                } else if (ds_vec_size(&s->check_defs)) {
                    status = set_mode(db, u, s->constraints_deferred);
                    if (status != DB_OK) return status;
                }
            }
            if (!db_is_assertion(t) || !assertion_deferrable(t)) continue;
            for (n = 0; n < ds_vec_size(&s->check_defs); n++)
                if (!strcmp(t->name, ((db_check_def_t *)ds_vec_at(&s->check_defs, n))->name)) break;
            if (ds_vec_size(&s->check_defs) && n == ds_vec_size(&s->check_defs)) continue;
            if (pass == 0) {
                status = db_check_assertions(db, 0, 1, t);
                if (status != DB_OK) return status;
            } else if (ds_vec_size(&s->check_defs)) {
                status = set_mode(db, t, s->constraints_deferred);
                if (status != DB_OK) return status;
            }
        }
    }
    /* ALL: one mode for every constraint, those made later too. */
    return ds_vec_size(&s->check_defs) ? DB_OK : set_mode(db, NULL, s->constraints_deferred);
}

db_status_t db_enforce_references(db_t *db, size_t mark)
{
    ds_vec_t refs;
    rules_cache_t cache;
    fk_ref_t *ref;
    size_t start, end, i;
    db_status_t status;
    /* The rows the statement wrote are locked before its constraints
     * are checked, as PostgreSQL's row locks come before its foreign key
     * triggers: a row another transaction holds waits first, and under a
     * snapshot one a later commit wrote fails with 40001 first. */
    if (db->transaction && db->execute_depth <= 1) {
        status = db->parked ? db_txn_conflicts(db, mark) : DB_OK;
        if (status == DB_OK && db->hidden) status = db_snapshot_conflicts(db, mark);
        if (status != DB_OK) return status;
    }
    ds_vec_init(&refs, sizeof(fk_ref_t), &db->context);
    ds_vec_init(&cache.tables, sizeof(db_table_t *), &db->context);
    ds_vec_init(&cache.rules, sizeof(db_stmt_t *), &db->context);
    cache.lock = lock_level(db, 1);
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
        scope_init(&scope, 0, NULL, cache.lock);
        status = final_checks(db, &refs, mark, &cache, &scope);
    }
    for (i = 0; i < ds_vec_size(&cache.rules); i++) db_finalize(*(db_stmt_t **)ds_vec_at(&cache.rules, i));
    ds_vec_destroy(&cache.tables);
    ds_vec_destroy(&cache.rules);
    ds_vec_destroy(&refs);
    return status;
}
