#include "internal.h"
#include <stdio.h>

/* ALTER TABLE ... ADD [CONSTRAINT name] CHECK | UNIQUE | FOREIGN KEY and
 * ALTER TABLE ... DROP CONSTRAINT name. Each is one journal entry whose
 * `constraint` names the kind. ADD checks the rows the table holds before
 * it keeps the constraint, and its entry lists what it added (for the
 * log). DROP keeps the removed constraint in its entry, with its place at
 * `first`, until COMMIT frees it or undo puts it back. Most constraints on
 * fresh tables still belong to CREATE. Ordinary named UNIQUE indexes,
 * ALTER-added foreign keys and CHECKs that share an ordinary index name
 * can instead keep their own WAL order even when installed after data. */

static db_check_t *check_at(const db_table_t *t, size_t i)
{
    return (db_check_t *)ds_vec_at((ds_vec_t *)&t->checks, i);
}

static db_unique_t *unique_at(const db_table_t *t, size_t i)
{
    return *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
}

static db_foreign_key_t *foreign_at(const db_table_t *t, size_t i)
{
    return *(db_foreign_key_t **)ds_vec_at((ds_vec_t *)&t->foreign_keys, i);
}

/* Constraints only: CREATE UNIQUE INDEX makes a UNIQUE map that is not one. */
int db_has_constraint(const db_table_t *t, const char *name)
{
    char pk[72];
    size_t i;
    if (t->primary != DB_NONE) {
        db_primary_name(t, pk);
        if (!strcmp(pk, name)) return 1;
    }
    for (i = 0; i < ds_vec_size(&t->checks); i++) if (!strcmp(check_at(t, i)->name, name)) return 1;
    for (i = 0; i < ds_vec_size(&t->uniques); i++)
        if (!unique_at(t, i)->index && !strcmp(unique_at(t, i)->name, name)) return 1;
    for (i = 0; i < ds_vec_size(&t->foreign_keys); i++) if (!strcmp(foreign_at(t, i)->name, name)) return 1;
    return 0;
}

static db_status_t refuse_new_table(db_t *db, const db_table_t *t)
{
    db_change_t *entry;
    size_t i;
    for (i = 0; i < ds_vec_size(&db->journal); i++) {
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->kind == ST_CREATE && entry->table == t)
            return db_fail(db, DB_STATE, 0, "change the constraints of a table created in this transaction after COMMIT");
    }
    return DB_OK;
}

static db_status_t add_check(db_stmt_t *s, db_change_t *change)
{
    db_t *db;
    db_table_t *t;
    db_check_def_t *def;
    db_check_t check;
    db_stmt_t *rules;
    const db_value_t *row;
    db_row_holder_t held;
    size_t pos;
    db_status_t status;
    db = s->db;
    t = s->table;
    rules = NULL;
    memset(&held, 0, sizeof(held));
    def = (db_check_def_t *)ds_vec_at(&s->check_defs, 0);
    check.name = db_copy(db, def->name, strlen(def->name));
    check.text = db_copy(db, def->text, strlen(def->text));
    check.separate_wal = 1;
    ds_vec_init(&change->items, sizeof(db_check_t), &db->context);
    if (!check.name || !check.text || ds_vec_reserve(&change->items, 1) != DS_OK ||
        ds_vec_push(&t->checks, &check) != DS_OK) {
        db_free(db, check.name);
        db_free(db, check.text);
        ds_vec_destroy(&change->items);
        return db_alloc_error(db);
    }
    /* The table's own UPDATE compiles every CHECK, the new one included;
     * one with a subquery is checked over the whole table (F671). */
    status = db_rules_statement(db, t, &rules);
    for (pos = 0; status == DB_OK && pos < ds_vec_size(&t->rows); pos++) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        row = db_row_peek(db, t, db_slot(t, pos), &held);
        if (row) status = db_check_row(rules, row);
        if (status == DB_OK) status = db_row_fault_check(db);
    }
    db_row_holder_release(db, &held);
    db_finalize(rules);
    if (status == DB_OK && db_check_enforced(check.text) && db_check_subquery(check.text))
        status = db_table_check_holds(db, t, &check);
    if (status == DB_CONSTRAINT) status = db_check_rows(db, t);
    if (status != DB_OK) {
        ds_vec_pop(&t->checks, NULL);
        db_free(db, check.name);
        db_free(db, check.text);
        ds_vec_destroy(&change->items);
        return status;
    }
    ds_vec_push(&change->items, &check);
    change->constraint = DB_CONSTRAINT_CHECK;
    t->version = ++db->layout_epoch;
    return DB_OK;
}

/* The first stored row with NULL in one of the columns, as its column. */
static int key_has_null(db_t *db, db_table_t *t, const size_t *columns, size_t count, size_t *column)
{
    const db_value_t *row;
    db_row_holder_t held;
    size_t pos, i;
    memset(&held, 0, sizeof(held));
    for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
        row = db_row_peek(db, t, db_slot(t, pos), &held);
        for (i = 0; row && i < count; i++)
            if (row[columns[i]].type == DB_NULL) {
                *column = columns[i];
                db_row_holder_release(db, &held);
                return 1;
            }
    }
    db_row_holder_release(db, &held);
    return 0;
}

/* ---- a PRIMARY KEY as the table's own key ---------------------------- */

/* A PRIMARY KEY on one INTEGER or BIGINT column of a resident table that
 * has none is the table's own key, as CREATE TABLE makes it: its map
 * numbers the rows, and point lookups, ranges and key order read it. ADD
 * PRIMARY KEY makes it so too (pgbench and pg_restore add theirs after
 * loading the rows); the log keeps it as a primary UNIQUE, which replay
 * makes the key again by the same rule. flags as db_unique_add's. */
static int becomes_key(const db_table_t *t, const size_t *columns, size_t count, int flags)
{
    const db_column_t *col;
    if (count != 1 || !(flags & 4) || (flags & (26 | DB_UNIQUE_INCLUDE)) || t->primary != DB_NONE || t->disk ||
        db_unique_primary(t))
        return 0;
    col = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, columns[0]);
    return col->type == DB_INTEGER || col->type == DB_BIGINT;
}

/* The table's key, on column, from its rows: DB_OK, or the error (a
 * duplicate key's) with the map left empty. */
static db_status_t promote_key(db_t *db, db_table_t *t, size_t column, const char *name)
{
    db_row_holder_t held;
    const db_value_t *row;
    db_key_t key;
    size_t pos;
    char *copy, message[128];
    db_status_t status;
    copy = name ? db_copy(db, name, strlen(name)) : NULL;
    if (name && !copy) return db_alloc_error(db);
    memset(&held, 0, sizeof(held));
    t->has_key_high = 0;
    status = DB_OK;
    for (pos = 0; status == DB_OK && pos < ds_vec_size(&t->rows); pos++) {
        row = db_row_peek(db, t, db_slot(t, pos), &held);
        if (!row) continue;
        if (!db_primary_key(&row[column], &key)) status = db_fail(db, DB_CONSTRAINT, 0, "invalid primary key value");
        else if (db_keymap_contains(&t->index, &key)) {
            if (name) sprintf(message, "%.63s", name);
            else sprintf(message, "%.54s_pkey", db_bare_name(t->name));
            status = db_duplicated_key(db, t, message, &column, 1, row);
        } else if (db_keymap_insert(&t->index, &key, pos) != DS_OK) status = db_alloc_error(db);
        else db_note_key(db, t, &key);
    }
    db_row_holder_release(db, &held);
    if (status == DB_OK && db->row_fault != DB_OK) status = db_row_fault_check(db);
    if (status != DB_OK) {
        db_keymap_clear(&t->index);
        t->has_key_high = 0;
        db_free(db, copy);
        return status;
    }
    ((db_column_t *)ds_vec_at(&t->columns, column))->primary = 1;
    t->primary = column;
    t->primary_name = copy;
    t->version = ++db->layout_epoch;
    return DB_OK;
}

/* The table's key no longer: its map emptied (its memory kept), its name
 * freed (the caller took it when it keeps it). */
static void demote_key(db_t *db, db_table_t *t)
{
    ((db_column_t *)ds_vec_at(&t->columns, t->primary))->primary = 0;
    t->primary = DB_NONE;
    db_free(db, t->primary_name);
    t->primary_name = NULL;
    db_keymap_clear(&t->index);
    t->has_key_high = 0;
    db_key_order_drop(db, t);
    t->version = ++db->layout_epoch;
}

/* A PRIMARY KEY makes its columns NOT NULL. ADD notes the columns it
 * changed in the entry's `assigned`, so undo restores them. */
static void primary_not_null(db_table_t *t, const db_unique_t *u, db_change_t *change)
{
    db_column_t *col;
    size_t i;
    for (i = 0; u->primary && i < u->count; i++) {
        col = (db_column_t *)ds_vec_at(&t->columns, u->columns[i]);
        if (col->not_null) continue;
        col->not_null = 1;
        if (change) change->assigned[u->columns[i] / 8] |= (unsigned char)(1 << (u->columns[i] % 8));
    }
}

static db_status_t add_unique(db_stmt_t *s, db_change_t *change)
{
    db_t *db;
    db_table_t *t;
    db_unique_def_t *def;
    db_unique_t *u;
    db_status_t status;
    size_t column;
    char message[128];
    db = s->db;
    t = s->table;
    def = (db_unique_def_t *)ds_vec_at(&s->unique_defs, 0);
    if (def->primary && db_has_primary(t)) {
        sprintf(message, "multiple primary keys for table \"%.63s\" are not allowed", db_bare_name(t->name));
        return db_fail_state(db, "42P16", DB_CONSTRAINT, 0, message);
    }
    if (def->primary && key_has_null(db, t, def->index, def->count, &column))
        return db_null_rows(db, t, ((db_column_t *)ds_vec_at(&t->columns, column))->name, 0);
    if (becomes_key(t, def->index, def->count, def->nulls_not_distinct | (def->primary << 2) |
                                                (def->overlaps ? 8 : 0) | (def->deferrable << 4) |
                                                (def->include_count ? DB_UNIQUE_INCLUDE : 0))) {
        db_column_t *col;
        change->new_name = db_copy(db, def->name, strlen(def->name));
        if (!change->new_name) return db_alloc_error(db);
        status = promote_key(db, t, def->index[0], def->name);
        if (status != DB_OK) {
            db_free(db, change->new_name);
            change->new_name = NULL;
            return status;
        }
        change->constraint = DB_CONSTRAINT_KEY;
        change->first = def->index[0];
        col = (db_column_t *)ds_vec_at(&t->columns, def->index[0]);
        if (!col->not_null) {
            col->not_null = 1;
            change->assigned[def->index[0] / 8] |= (unsigned char)(1 << (def->index[0] % 8));
        }
        return DB_OK;
    }
    ds_vec_init(&change->items, sizeof(db_unique_t *), &db->context);
    if (ds_vec_reserve(&change->items, 1) != DS_OK) return db_alloc_error(db);
    status = db_unique_add_including(db, t, def->name, def->index, def->count, def->include_index,
                                     def->include_count, def->nulls_not_distinct | (def->primary << 2) |
                                     (def->overlaps || def->exclusion ? 8 : 0) | (def->deferrable << 4) |
                                     (def->initially_deferred << 5));
    if (status != DB_OK) { ds_vec_destroy(&change->items); return status; }
    u = unique_at(t, ds_vec_size(&t->uniques) - 1);
    if (def->exclusion) db_unique_exclusion(u, def->exclude, def->exclusion);
    status = u->overlaps ? db_overlaps_check(db, t, u, NULL, 0) : db_unique_fill(db, t, u);
    if (status != DB_OK) {
        ds_vec_pop(&t->uniques, NULL);
        db_unique_free(db, u);
        ds_vec_destroy(&change->items);
        return status;
    }
    u->separate_wal = 1;
    ds_vec_push(&change->items, &u);
    change->constraint = DB_CONSTRAINT_UNIQUE;
    primary_not_null(t, u, change);
    t->version = ++db->layout_epoch;
    return DB_OK;
}

static db_status_t add_foreign(db_stmt_t *s, db_change_t *change)
{
    db_t *db;
    db_table_t *t;
    db_foreign_key_t *fk;
    db_status_t status;
    db = s->db;
    t = s->table;
    ds_vec_init(&change->items, sizeof(db_foreign_key_t *), &db->context);
    if (ds_vec_reserve(&change->items, 1) != DS_OK) return db_alloc_error(db);
    status = db_attach_foreign_keys(s, t);
    if (status != DB_OK) { ds_vec_destroy(&change->items); return status; }
    fk = foreign_at(t, ds_vec_size(&t->foreign_keys) - 1);
    status = db_validate_foreign_key(db, t, fk);
    if (status != DB_OK) {
        ds_vec_pop(&t->foreign_keys, NULL);
        db_foreign_key_free(db, fk);
        ds_vec_destroy(&change->items);
        return status;
    }
    fk->separate_wal = 1;
    ds_vec_push(&change->items, &fk);
    change->constraint = DB_CONSTRAINT_FOREIGN;
    return DB_OK;
}

/* ALTER COLUMN c ADD GENERATED {ALWAYS | BY DEFAULT} AS IDENTITY: an
 * existing NOT NULL integer column without a default becomes the table's
 * identity column. */
static db_status_t add_identity(db_stmt_t *s, db_change_t *change)
{
    db_t *db;
    db_table_t *t;
    db_column_t *col;
    db_sequence_def_t def;
    db_sequence_t *seq;
    db_status_t status;
    size_t i;
    db = s->db;
    t = s->table;
    if (t->identity) return db_fail(db, DB_CONSTRAINT, 0, "a table has at most one identity column");
    for (i = 0; i < ds_vec_size(&t->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at(&t->columns, i))->name, s->identity_target)) break;
    if (i == ds_vec_size(&t->columns)) return db_fail(db, DB_NOT_FOUND, 0, "unknown column");
    col = (db_column_t *)ds_vec_at(&t->columns, i);
    if (col->type != DB_INTEGER && col->type != DB_BIGINT)
        return db_fail(db, DB_TYPE, 0, "an identity column is SMALLINT, INTEGER or BIGINT");
    if (!col->not_null)
        return db_fail(db, DB_CONSTRAINT, 0, "a column is declared NOT NULL before it becomes an identity");
    if (col->has_default) return db_fail(db, DB_CONSTRAINT, 0, "an identity column takes no DEFAULT");
    if (db_is_generated(t, i)) return db_fail(db, DB_CONSTRAINT, 0, "a generated column cannot be an identity");
    def = *s->sequence_def;
    def.has_type = 1;
    def.type = col->type;
    def.smallint = col->smallint;
    seq = (db_sequence_t *)db_calloc(db, 1, sizeof(*seq));
    if (!seq) return db_alloc_error(db);
    status = db_sequence_define(db, seq, &def, NULL);
    if (status != DB_OK) { db_free(db, seq); return status; }
    t->identity = seq;
    t->identity_column = i;
    t->identity_always = s->identity_always;
    change->constraint = DB_CONSTRAINT_IDENTITY;
    change->first = i;
    t->version = ++db->layout_epoch;
    return DB_OK;
}

/* A table the transaction created takes constraints too: one added after
 * its CREATE has its own record (separate_wal), and the table's key and
 * identity, and what a DROP removes of its CREATE, are in the CREATE's
 * record as the transaction ends (folded, snapshot.c). */
db_status_t db_add_constraint(db_stmt_t *s, db_change_t *change)
{
    change->table = s->table;
    change->name = s->table->name;
    if (s->identity_add) return add_identity(s, change);
    if (ds_vec_size(&s->check_defs)) return add_check(s, change);
    if (ds_vec_size(&s->unique_defs)) return add_unique(s, change);
    return add_foreign(s, change);
}

/* DROP TABLE ... CASCADE: the foreign key at `index` of t, which
 * references the table, journaled in change. */
db_status_t db_drop_foreign_key(db_t *db, db_table_t *t, size_t index, db_change_t *change)
{
    db_foreign_key_t *fk;
    ds_vec_init(&change->items, sizeof(db_foreign_key_t *), &db->context);
    if (ds_vec_reserve(&change->items, 1) != DS_OK) return db_alloc_error(db);
    fk = foreign_at(t, index);
    ds_vec_erase(&t->foreign_keys, index, NULL);
    ds_vec_push(&change->items, &fk);
    change->kind = ST_DROP_CONSTRAINT;
    change->table = t;
    change->name = t->name;
    change->constraint = DB_CONSTRAINT_FOREIGN;
    change->first = index;
    return DB_OK;
}

/* ALTER COLUMN c DROP IDENTITY: an ordinary column again, NOT NULL and
 * its values kept; the change keeps the identity's generator, its place
 * and ALWAYS (restart_identity) for undo, and the column's name for its
 * record. */
static db_status_t drop_identity(db_stmt_t *s, db_change_t *change)
{
    db_t *db;
    db_table_t *t;
    db_column_t *col;
    char message[200];
    size_t i;
    db = s->db;
    t = s->table;
    for (i = 0; i < ds_vec_size(&t->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at(&t->columns, i))->name, s->identity_target)) break;
    if (i == ds_vec_size(&t->columns)) {
        sprintf(message, "column \"%.63s\" of relation \"%.63s\" does not exist", s->identity_target,
                db_bare_name(t->name));
        return db_fail_state(db, "42703", DB_NOT_FOUND, 0, message);
    }
    col = (db_column_t *)ds_vec_at(&t->columns, i);
    if (!t->identity || t->identity_column != i) {
        sprintf(message, "column \"%.63s\" of relation \"%.63s\" is not an identity column", col->name,
                db_bare_name(t->name));
        return db_fail_state(db, "55000", DB_STATE, 0, message);
    }
    if (t->disk) return db_fail(db, DB_STATE, 0, "paged database is read-only");
    ds_vec_init(&change->items, sizeof(db_sequence_t *), &db->context);
    change->old_name = db_copy(db, col->name, strlen(col->name));
    if (!change->old_name || ds_vec_reserve(&change->items, 1) != DS_OK) {
        db_free(db, change->old_name);
        change->old_name = NULL;
        ds_vec_destroy(&change->items);
        return db_alloc_error(db);
    }
    ds_vec_push(&change->items, &t->identity);
    change->constraint = DB_CONSTRAINT_IDENTITY;
    change->first = i;
    change->restart_identity = t->identity_always;
    db_sequence_range_drop(db, t);
    t->identity = NULL;
    t->identity_column = 0;
    t->identity_always = 0;
    t->version = ++db->layout_epoch;
    return DB_OK;
}

/* PostgreSQL's 2BP01 for a key that a foreign key needs, without
 * CASCADE (db.c drops those with it). */
static db_status_t key_needed(db_t *db, const db_table_t *t, const char *name, int index)
{
    char message[220];
    if (index) sprintf(message, "cannot drop index %.63s because other objects depend on it", name);
    else sprintf(message, "cannot drop constraint %.63s on table %.63s because other objects depend on it", name,
                 db_bare_name(t->name));
    return db_fail_state(db, "2BP01", DB_CONSTRAINT, 0, message);
}

db_status_t db_drop_constraint(db_stmt_t *s, db_change_t *change)
{
    db_t *db;
    db_table_t *t;
    const char *name;
    char pk[72];
    size_t i;
    db = s->db;
    t = s->table;
    name = s->constraint_name;
    change->table = t;
    change->name = t->name;
    if (s->identity_add < 0) return drop_identity(s, change);
    if (s->new_name) {
        /* RENAME CONSTRAINT: the entry becomes a rename's. */
        change->kind = ST_RENAME_COLUMN;
        return db_rename_constraint(db, change, t->name, name, s->new_name, s->index_unique);
    }
    change->name = t->name;
    for (i = 0; i < ds_vec_size(&t->checks); i++) {
        db_check_t check;
        if (strcmp(check_at(t, i)->name, name)) continue;
        ds_vec_init(&change->items, sizeof(db_check_t), &db->context);
        if (ds_vec_reserve(&change->items, 1) != DS_OK) return db_alloc_error(db);
        ds_vec_erase(&t->checks, i, &check);
        ds_vec_push(&change->items, &check);
        change->constraint = DB_CONSTRAINT_CHECK;
        change->first = i;
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        db_unique_t *u;
        u = unique_at(t, i);
        if (u->index || strcmp(u->name, name)) continue;
        if (db_unique_referenced(db, t, u)) return key_needed(db, t, u->name, 0);
        ds_vec_init(&change->items, sizeof(db_unique_t *), &db->context);
        if (ds_vec_reserve(&change->items, 1) != DS_OK) return db_alloc_error(db);
        ds_vec_erase(&t->uniques, i, NULL);
        /* Kept by no write while it is out: its companion goes. */
        db_unique_drop_companion(db, u);
        ds_vec_push(&change->items, &u);
        change->constraint = DB_CONSTRAINT_UNIQUE;
        change->first = i;
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    for (i = 0; i < ds_vec_size(&t->foreign_keys); i++) {
        db_foreign_key_t *fk;
        fk = foreign_at(t, i);
        if (strcmp(fk->name, name)) continue;
        ds_vec_init(&change->items, sizeof(db_foreign_key_t *), &db->context);
        if (ds_vec_reserve(&change->items, 1) != DS_OK) return db_alloc_error(db);
        ds_vec_erase(&t->foreign_keys, i, NULL);
        ds_vec_push(&change->items, &fk);
        change->constraint = DB_CONSTRAINT_FOREIGN;
        change->first = i;
        return DB_OK;
    }
    if (t->primary != DB_NONE) db_primary_name(t, pk);
    if (t->primary != DB_NONE && !strcmp(pk, name)) {
        /* The table's own key: its map goes to the entry, which COMMIT
         * frees and an undo brings back whole. */
        db_keymap_t *kept;
        char *kept_name;
        if (t->disk) return db_fail(db, DB_STATE, 0, "paged database is read-only");
        if (db_primary_referenced(db, t)) return key_needed(db, t, pk, 0);
        kept_name = t->primary_name ? t->primary_name : db_copy(db, pk, strlen(pk));
        kept = kept_name ? (db_keymap_t *)db_alloc(db, sizeof(*kept)) : NULL;
        if (kept) ds_vec_init(&change->items, sizeof(db_keymap_t *), &db->context);
        if (!kept || ds_vec_reserve(&change->items, 1) != DS_OK) {
            if (kept) ds_vec_destroy(&change->items);
            db_free(db, kept);
            if (kept_name != t->primary_name) db_free(db, kept_name);
            return db_alloc_error(db);
        }
        *kept = t->index;
        if (db_keymap_init(&t->index, db) != DS_OK) {
            t->index = *kept;
            db_free(db, kept);
            ds_vec_destroy(&change->items);
            if (kept_name != t->primary_name) db_free(db, kept_name);
            return db_alloc_error(db);
        }
        ds_vec_push(&change->items, &kept);
        change->constraint = DB_CONSTRAINT_KEY;
        change->first = t->primary;
        change->old_name = kept_name;
        t->primary_name = NULL;
        ((db_column_t *)ds_vec_at(&t->columns, t->primary))->primary = 0;
        t->primary = DB_NONE;
        db_key_order_drop(db, t);
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    return db_fail(db, DB_NOT_FOUND, 0, "unknown constraint");
}

static db_index_t *secondary_at(const db_table_t *t, size_t i)
{
    return *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
}

/* Only the internal expression index builder may add a UNIQUE key to a
 * newly created table, on a just-appended hidden generated column and
 * before any data. Its final descriptor folds into the CREATE WAL image. */
static int pending_expression_key(db_t *db, const db_table_t *t, const db_unique_def_t *def)
{
    const db_change_t *e;
    const db_column_change_t *shape;
    size_t i, j;
    if (!db->internal_auth || ds_vec_size((ds_vec_t *)&t->rows)) return 0;
    for (i = ds_vec_size(&db->journal); i > 0; --i) {
        e = (const db_change_t *)ds_vec_at(&db->journal, i-1);
        if (e->table != t || e->kind != ST_ADD_COLUMN) continue;
        shape = e->shape;
        if (!shape || shape->action != 7 || strncmp(shape->column.name, ".ix", 3)) return 0;
        for (j = 0; j < def->count; ++j)
            if (def->index[j] == shape->index) return 1;
        return 0;
    }
    return 0;
}

/* CREATE [UNIQUE] INDEX. A UNIQUE index is a UNIQUE map flagged as an
 * index, checked like ADD UNIQUE. A nonunique index on a table created
 * in this transaction folds into the CREATE TABLE record, as does a
 * UNIQUE expression index whose hidden column had to be there first.
 * Ordinary UNIQUE indexes take effect at their own WAL record. */
/* CREATE INDEX CONCURRENTLY in a server (index.c's builds): the first
 * run begins the build and fails with DB_BUSY, which the server meets by
 * stepping the build between rounds and running the statement again;
 * once the build has passed every row, the run publishes its index. */
static db_status_t concurrent_index(db_stmt_t *s, db_table_t *t, const db_unique_def_t *def,
                                    const db_index_options_t *options, db_index_t **out)
{
    db_t *db;
    db_index_build_t *b;
    db_status_t status;
    db = s->db;
    if (db->transaction)
        return db_fail_state(db, "25001", DB_STATE, 0,
                             "CREATE INDEX CONCURRENTLY cannot run inside a transaction block");
    b = t->build;
    if (b && !strcmp(b->index->name, def->name)) {
        if (b->failed) {
            int failed;
            failed = b->failed;
            db_index_build_free(db, t);
            return failed == 1 ?
                db_fail_state(db, "55000", DB_STATE, 0, "the table's columns changed while the index was built") :
                db_alloc_error(db);
        }
        if (b->restart || b->next < b->end)
            return db_fail_state(db, "55006", DB_BUSY, 0, "the index is being built");
        *out = b->index;
        db_free(db, b);
        t->build = NULL;
        return DB_OK;
    }
    if (b) return db_fail_state(db, "55006", DB_STATE, 0, "another index is being built on this table");
    status = db_index_build_begin(db, t, def->name, def->index, def->count, options);
    return status == DB_OK ? db_fail_state(db, "55006", DB_BUSY, 0, "the index is being built") : status;
}

db_status_t db_create_index(db_stmt_t *s, db_change_t *change)
{
    db_t *db;
    db_table_t *t;
    db_unique_def_t *def;
    db_index_t *ix;
    db_status_t status;
    db = s->db;
    t = s->table;
    def = (db_unique_def_t *)ds_vec_at(&s->unique_defs, 0);
    change->kind = ST_ADD_CONSTRAINT;
    change->table = t;
    change->name = t->name;
    if (s->index_unique) {
        db_unique_t *u;
        size_t i;
        int expression;
        expression = 0;
        for (i = 0; i < def->count; i++)
            if (db_hidden_column((db_column_t *)ds_vec_at(&t->columns, def->index[i]))) expression = 1;
        status = expression && !pending_expression_key(db, t, def) ? refuse_new_table(db, t) : DB_OK;
        if (status == DB_OK) status = add_unique(s, change);
        if (status == DB_OK) {
            u = unique_at(t, ds_vec_size(&t->uniques) - 1);
            u->index = 1;
            u->separate_wal = !expression;
        }
        return status;
    }
    ds_vec_init(&change->items, sizeof(db_index_t *), &db->context);
    if (ds_vec_reserve(&change->items, 1) != DS_OK || ds_vec_reserve(&t->indexes, ds_vec_size(&t->indexes) + 1) != DS_OK) {
        ds_vec_destroy(&change->items);
        return db_alloc_error(db);
    }
    {
        /* The structures WITH names; the connection's for the others. */
        db_index_options_t options;
        db_index_default_options(db, s->index_options.method, &options);
        if (s->index_given & 1) options.map = s->index_options.map;
        if (s->index_given & 2) options.order = s->index_options.order;
        if (options.method == DB_METHOD_HNSW || options.method == DB_METHOD_IVFFLAT)
            options.metric = s->index_options.metric;
        if ((s->index_given & DB_INDEX_CONCURRENTLY) && db->concurrent_builds && !t->disk && !t->temporary &&
            options.method != DB_METHOD_HNSW && options.method != DB_METHOD_IVFFLAT) {
            status = concurrent_index(s, t, def, &options, &ix);
            if (status != DB_OK) ds_vec_destroy(&change->items);
            if (status != DB_OK) return status;
            goto built;
        }
        status = db_index_new(db, t, def->name, def->index, def->count, &options, &ix);
        /* An HNSW index's graph is made now, not by the first query. */
        if (status == DB_OK && (options.method == DB_METHOD_HNSW || options.method == DB_METHOD_IVFFLAT) &&
            !t->disk) {
            status = db_hnsw_ready(db, t, ix);
            if (status != DB_OK) db_index_free(db, ix);
        }
    }
    if (status != DB_OK) { ds_vec_destroy(&change->items); return status; }
built:
    ds_vec_push(&t->indexes, &ix);
    ds_vec_push(&change->items, &ix);
    change->constraint = DB_CONSTRAINT_INDEX;
    /* Statements prepared before plan again, and can use it. */
    t->version = ++db->layout_epoch;
    return DB_OK;
}

db_status_t db_drop_index(db_stmt_t *s, db_change_t *change)
{
    db_t *db;
    db_table_t *t;
    size_t i;
    db = s->db;
    t = s->table;
    change->kind = ST_DROP_CONSTRAINT;
    change->table = t;
    change->name = t->name;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        db_index_t *ix;
        ix = secondary_at(t, i);
        if (strcmp(ix->name, s->constraint_name)) continue;
        ds_vec_init(&change->items, sizeof(db_index_t *), &db->context);
        if (ds_vec_reserve(&change->items, 1) != DS_OK) return db_alloc_error(db);
        ds_vec_erase(&t->indexes, i, NULL);
        ds_vec_push(&change->items, &ix);
        change->constraint = DB_CONSTRAINT_INDEX;
        change->first = i;
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        db_unique_t *u;
        u = unique_at(t, i);
        if (!u->index || strcmp(u->name, s->constraint_name)) continue;
        if (db_unique_referenced(db, t, u)) return key_needed(db, t, u->name, 1);
        ds_vec_init(&change->items, sizeof(db_unique_t *), &db->context);
        if (ds_vec_reserve(&change->items, 1) != DS_OK) return db_alloc_error(db);
        ds_vec_erase(&t->uniques, i, NULL);
        db_unique_drop_companion(db, u);
        ds_vec_push(&change->items, &u);
        change->constraint = DB_CONSTRAINT_UNIQUE;
        change->first = i;
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    return db_fail(db, DB_NOT_FOUND, 0, "unknown index");
}

/* Reverse order guarantees an added constraint is last again, and a
 * removed one's vector kept the capacity to take it back. */
void db_undo_constraint(db_t *db, db_change_t *change)
{
    db_table_t *t;
    t = change->table;
    if (change->kind == ST_ADD_CONSTRAINT && change->constraint == DB_CONSTRAINT_IDENTITY) {
        db_sequence_range_drop(db, t);
        db_free(db, t->identity);
        t->identity = NULL;
        t->identity_column = 0;
        t->identity_always = 0;
    } else if (change->constraint == DB_CONSTRAINT_IDENTITY) {
        /* DROP IDENTITY undone: the generator back where it was. */
        t->identity = *(db_sequence_t **)ds_vec_at(&change->items, 0);
        t->identity_column = change->first;
        t->identity_always = change->restart_identity;
        ds_vec_clear(&change->items);
        t->version = ++db->layout_epoch;
    } else if (change->constraint == DB_CONSTRAINT_KEY) {
        size_t i;
        if (change->kind == ST_ADD_CONSTRAINT) {
            demote_key(db, t);
            for (i = 0; i < ds_vec_size(&t->columns); i++)
                if (change->assigned[i / 8] & (1 << (i % 8))) ((db_column_t *)ds_vec_at(&t->columns, i))->not_null = 0;
            return;
        }
        /* The dropped key back whole: the changes after the drop were
         * undone first, so its map is the rows' again. */
        {
            db_keymap_t *kept;
            kept = *(db_keymap_t **)ds_vec_at(&change->items, 0);
            db_keymap_destroy(&t->index);
            t->index = *kept;
            db_free(db, kept);
        }
        ((db_column_t *)ds_vec_at(&t->columns, change->first))->primary = 1;
        t->primary = change->first;
        t->primary_name = change->old_name;
        change->old_name = NULL;
        db_key_order_drop(db, t);
        t->version = ++db->layout_epoch;
        return;
    } else if (change->kind == ST_ADD_CONSTRAINT) {
        if (change->constraint == DB_CONSTRAINT_CHECK) {
            db_check_t check;
            ds_vec_pop(&t->checks, &check);
            db_free(db, check.name);
            db_free(db, check.text);
        } else if (change->constraint == DB_CONSTRAINT_UNIQUE) {
            db_unique_t *u;
            size_t i;
            ds_vec_pop(&t->uniques, &u);
            db_unique_free(db, u);
            for (i = 0; i < ds_vec_size(&t->columns); i++)
                if (change->assigned[i / 8] & (1 << (i % 8))) ((db_column_t *)ds_vec_at(&t->columns, i))->not_null = 0;
        } else if (change->constraint == DB_CONSTRAINT_INDEX) {
            db_index_t *ix;
            ds_vec_pop(&t->indexes, &ix);
            db_index_free(db, ix);
        } else {
            db_foreign_key_t *fk;
            ds_vec_pop(&t->foreign_keys, &fk);
            db_foreign_key_free(db, fk);
        }
    } else if (change->constraint == DB_CONSTRAINT_CHECK)
        (void)ds_vec_insert(&t->checks, change->first, ds_vec_at(&change->items, 0));
    else if (change->constraint == DB_CONSTRAINT_UNIQUE)
        (void)ds_vec_insert(&t->uniques, change->first, ds_vec_at(&change->items, 0));
    else if (change->constraint == DB_CONSTRAINT_INDEX)
        (void)ds_vec_insert(&t->indexes, change->first, ds_vec_at(&change->items, 0));
    else (void)ds_vec_insert(&t->foreign_keys, change->first, ds_vec_at(&change->items, 0));
    if (change->constraint != DB_CONSTRAINT_FOREIGN) t->version = ++db->layout_epoch;
}

/* COMMIT frees what DROP removed; the table owns what ADD added. */
void db_finish_constraint(db_t *db, db_change_t *change, int commit)
{
    if (change->kind == ST_DROP_CONSTRAINT && change->constraint == DB_CONSTRAINT_IDENTITY) {
        if (commit && change->items.data && ds_vec_size(&change->items))
            db_free(db, *(db_sequence_t **)ds_vec_at(&change->items, 0));
        if (change->items.data) ds_vec_destroy(&change->items);
        db_free(db, change->old_name);
        change->old_name = NULL;
        return;
    }
    if (change->kind == ST_ADD_CONSTRAINT && change->constraint == DB_CONSTRAINT_KEY) {
        db_free(db, change->new_name);
        change->new_name = NULL;
        return;
    }
    if (change->kind == ST_DROP_CONSTRAINT && change->constraint == DB_CONSTRAINT_KEY) {
        if (commit && change->items.data && ds_vec_size(&change->items)) {
            db_keymap_t *kept;
            kept = *(db_keymap_t **)ds_vec_at(&change->items, 0);
            db_keymap_destroy(kept);
            db_free(db, kept);
            db_free(db, change->old_name);
            change->old_name = NULL;
        }
        return;
    }
    if (change->kind != ST_DROP_CONSTRAINT || !commit || !change->items.data || !ds_vec_size(&change->items))
        return;
    if (change->constraint == DB_CONSTRAINT_CHECK) {
        db_check_t *check;
        check = (db_check_t *)ds_vec_at(&change->items, 0);
        db_free(db, check->name);
        db_free(db, check->text);
    } else if (change->constraint == DB_CONSTRAINT_UNIQUE)
        db_unique_free(db, *(db_unique_t **)ds_vec_at(&change->items, 0));
    else if (change->constraint == DB_CONSTRAINT_INDEX)
        db_index_free(db, *(db_index_t **)ds_vec_at(&change->items, 0));
    else db_foreign_key_free(db, *(db_foreign_key_t **)ds_vec_at(&change->items, 0));
}

/* The name a rename of kind sets: the key's, a CHECK's, a UNIQUE's, a
 * foreign key's or an index's; NULL for none of that name. */
static char **renamed_name(db_table_t *t, int kind, const char *name, int indexes)
{
    size_t i;
    db_unique_t *u;
    if (kind == DB_CONSTRAINT_CHECK || kind < 0)
        for (i = 0; i < ds_vec_size(&t->checks); i++)
            if (!strcmp(check_at(t, i)->name, name)) return &((db_check_t *)ds_vec_at(&t->checks, i))->name;
    if (kind == DB_CONSTRAINT_UNIQUE || kind < 0)
        for (i = 0; i < ds_vec_size(&t->uniques); i++) {
            u = unique_at(t, i);
            if ((!u->index || indexes) && !strcmp(u->name, name)) return &u->name;
        }
    if (kind == DB_CONSTRAINT_FOREIGN || kind < 0)
        for (i = 0; i < ds_vec_size(&t->foreign_keys); i++)
            if (!strcmp(foreign_at(t, i)->name, name)) return &foreign_at(t, i)->name;
    if ((kind == DB_CONSTRAINT_INDEX || kind < 0) && indexes)
        for (i = 0; i < ds_vec_size(&t->indexes); i++)
            if (!strcmp(secondary_at(t, i)->name, name)) return &secondary_at(t, i)->name;
    return NULL;
}

/* The kind of the constraint or index renamed_name found at *slot. */
/* A key renamed: its companion, made under the old name, goes. */
static void rename_companion(db_t *db, db_table_t *t, char **slot)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->uniques); i++)
        if (&unique_at(t, i)->name == slot) db_unique_drop_companion(db, unique_at(t, i));
}

static int renamed_kind(const db_table_t *t, char **slot)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->checks); i++)
        if (&((db_check_t *)ds_vec_at((ds_vec_t *)&t->checks, i))->name == slot) return DB_CONSTRAINT_CHECK;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) if (&unique_at(t, i)->name == slot) return DB_CONSTRAINT_UNIQUE;
    for (i = 0; i < ds_vec_size(&t->foreign_keys); i++)
        if (&foreign_at(t, i)->name == slot) return DB_CONSTRAINT_FOREIGN;
    return DB_CONSTRAINT_INDEX;
}

/* Whether the UNIQUE map or index renamed_name found keys a hidden column:
 * an expression's or a WHERE condition's, whose record (exprindex.c)
 * names the index. */
static int renamed_on_expression(const db_table_t *t, char **slot)
{
    size_t i, j, count;
    const size_t *columns;
    columns = NULL;
    count = 0;
    for (i = 0; i < ds_vec_size(&t->uniques); i++)
        if (&unique_at(t, i)->name == slot) { columns = unique_at(t, i)->columns; count = unique_at(t, i)->count; }
    for (i = 0; i < ds_vec_size(&t->indexes); i++)
        if (&secondary_at(t, i)->name == slot) {
            columns = secondary_at(t, i)->columns;
            count = secondary_at(t, i)->count;
        }
    for (j = 0; columns && j < count; j++)
        if (db_hidden_column((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, columns[j]))) return 1;
    return 0;
}

db_status_t db_rename_constraint(db_t *db, db_change_t *change, const char *table, const char *old,
                                 const char *replacement, int indexes)
{
    db_table_t **found, *t;
    char **slot, pk[72], message[200];
    const char *key;
    key = table;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found) return db_fail(db, DB_NOT_FOUND, 0, "unknown table");
    t = *found;
    if (t->view_text) return db_fail(db, DB_TYPE, 0, "a view has no constraints");
    change->table = t;
    change->name = t->name;
    change->first = DB_NONE;
    if (strlen(replacement) > 63) return db_fail(db, DB_LIMIT, 0, "identifiers must contain 1 to 63 bytes");
    slot = NULL;
    if (t->primary != DB_NONE) db_primary_name(t, pk);
    if (!(t->primary != DB_NONE && !strcmp(pk, old))) {
        slot = renamed_name(t, -1, old, indexes);
        if (!slot) {
            sprintf(message, "constraint \"%.63s\" for table \"%.63s\" does not exist", old, db_bare_name(t->name));
            return db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
        }
    }
    /* A key's or index's name is one of the indexes' names, which all
     * tables share here; a CHECK's or foreign key's, its table's. */
    if (strcmp(old, replacement) &&
        (db_has_constraint(t, replacement) || renamed_name(t, -1, replacement, 1) ||
         ((!slot || renamed_kind(t, slot) == DB_CONSTRAINT_UNIQUE || renamed_kind(t, slot) == DB_CONSTRAINT_INDEX) &&
          db_index_name_used(db, replacement)))) {
        sprintf(message, "constraint \"%.63s\" for relation \"%.63s\" already exists", replacement,
                db_bare_name(t->name));
        return db_fail_state(db, "42710", DB_CONSTRAINT, 0, message);
    }
    if (slot && (renamed_kind(t, slot) == DB_CONSTRAINT_UNIQUE || renamed_kind(t, slot) == DB_CONSTRAINT_INDEX) &&
        renamed_on_expression(t, slot))
        return db_fail_state(db, "0A000", DB_SYNTAX, 0,
                             "renaming an index on an expression or with a WHERE condition is not supported");
    change->new_name = db_copy(db, replacement, strlen(replacement));
    if (!change->new_name) return db_alloc_error(db);
    if (!slot) {
        /* The table's INTEGER key: its declared name, NULL for table_pkey. */
        change->constraint = DB_CONSTRAINT_KEY;
        change->old_name = t->primary_name;
        t->primary_name = change->new_name;
    } else {
        change->constraint = renamed_kind(t, slot);
        change->old_name = *slot;
        *slot = change->new_name;
        rename_companion(db, t, slot);
    }
    t->version = ++db->layout_epoch;
    return DB_OK;
}

void db_undo_constraint_rename(db_t *db, db_change_t *change)
{
    db_table_t *t;
    char **slot;
    t = change->table;
    if (change->constraint == DB_CONSTRAINT_KEY) t->primary_name = change->old_name;
    else {
        slot = renamed_name(t, change->constraint, change->new_name, 1);
        if (slot) *slot = change->old_name;
        if (slot) rename_companion(db, t, slot);
    }
    t->version = ++db->layout_epoch;
}

db_status_t db_replay_constraint_rename(db_t *db, db_table_t *t, int kind, const char *old, const char *replacement)
{
    char **slot, *copy;
    if (kind == DB_CONSTRAINT_KEY) {
        if (t->primary == DB_NONE) return db_fail(db, DB_CORRUPT, 0, "a stored key rename names no key");
        copy = db_copy(db, replacement, strlen(replacement));
        if (!copy) return db_alloc_error(db);
        db_free(db, t->primary_name);
        t->primary_name = copy;
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    slot = renamed_name(t, kind, old, 1);
    if (!slot) return DB_OK;
    copy = db_copy(db, replacement, strlen(replacement));
    if (!copy) return db_alloc_error(db);
    db_free(db, *slot);
    *slot = copy;
    rename_companion(db, t, slot);
    t->version = ++db->layout_epoch;
    return DB_OK;
}

/* Log replay of tag 13. */
db_status_t db_replay_constraint(db_t *db, db_table_t *t, int kind, const char *name, const char *text,
                                 const char *parent, const size_t *columns, const size_t *parent_columns,
                                 size_t count, int flags, const db_index_options_t *options,
                                 const unsigned char *exclude)
{
    db_status_t status;
    if (db_has_constraint(t, name)) return db_fail(db, DB_CORRUPT, 0, "duplicate stored constraint");
    if (kind == DB_CONSTRAINT_CHECK) {
        db_check_t check;
        if (ds_vec_size(&t->checks) == DB_MAX_CHECKS) return db_fail(db, DB_CORRUPT, 0, "too many stored CHECKs");
        check.name = db_copy(db, name, strlen(name));
        check.text = db_copy(db, text, strlen(text));
        check.separate_wal = 0;
        if (!check.name || !check.text || ds_vec_push(&t->checks, &check) != DS_OK) {
            db_free(db, check.name);
            db_free(db, check.text);
            return db_alloc_error(db);
        }
        if (db_check_subquery(check.text)) db->has_assertions = 1;
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    if (kind == DB_CONSTRAINT_INDEX) {
        db_index_t *ix;
        db_table_t *owner;
        db_unique_t *other;
        if (ds_vec_size(&t->indexes) == DB_MAX_INDEXES || db_index_named(db, name, &owner, &other) || other)
            return db_fail(db, DB_CORRUPT, 0, "invalid stored index");
        if (!db_index_options_valid(options)) return db_fail(db, DB_CORRUPT, 0, "invalid stored index");
        status = db_index_new(db, t, name, columns, count, options, &ix);
        if (status != DB_OK) return status;
        if (ds_vec_push(&t->indexes, &ix) != DS_OK) {
            db_index_free(db, ix);
            return db_alloc_error(db);
        }
        return DB_OK;
    }
    if (kind == DB_CONSTRAINT_UNIQUE) {
        db_unique_t *u;
        size_t column;
        if (ds_vec_size(&t->uniques) == DB_MAX_UNIQUES) return db_fail(db, DB_CORRUPT, 0, "too many stored UNIQUEs");
        if ((flags & 4) && (db_has_primary(t) || key_has_null(db, t, columns, count, &column)))
            return db_fail(db, DB_CORRUPT, 0, "invalid stored primary key");
        if ((flags & 8) && !t->period_name && !exclude)
            return db_fail(db, DB_CORRUPT, 0, "invalid stored WITHOUT OVERLAPS");
        if (becomes_key(t, columns, count, flags & 127)) {
            /* The table's own key, as when it was added. */
            status = promote_key(db, t, columns[0], name);
            if (status == DB_CONSTRAINT) return db_fail(db, DB_CORRUPT, 0, "invalid stored primary key");
            if (status != DB_OK) return status;
            ((db_column_t *)ds_vec_at(&t->columns, columns[0]))->not_null = 1;
            return DB_OK;
        }
        /* Its INCLUDE columns: parent_columns, their count from bit 8. */
        status = db_unique_add_including(db, t, name, columns, count, parent_columns, (size_t)(flags >> 8) & 127,
                                         flags & 63);
        if (status != DB_OK) return status;
        u = unique_at(t, ds_vec_size(&t->uniques) - 1);
        if (exclude) db_unique_exclusion(u, exclude, exclude[count]);
        status = u->overlaps ? db_overlaps_check(db, t, u, NULL, 0) : db_unique_fill(db, t, u);
        if (status != DB_OK) {
            ds_vec_pop(&t->uniques, NULL);
            db_unique_free(db, u);
            return status == DB_CONSTRAINT ? db_fail(db, DB_CORRUPT, 0, "stored rows violate a UNIQUE") : status;
        }
        primary_not_null(t, u, NULL);
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    if (ds_vec_size(&t->foreign_keys) == DB_MAX_FOREIGN_KEYS)
        return db_fail(db, DB_CORRUPT, 0, "too many stored foreign keys");
    return db_foreign_key_load(db, t, name, parent, columns, parent_columns, count, flags & 7,
                               (flags >> 3) & 7, (flags >> 6) & 1, (flags >> 8) & 7);
}

/* Log replay of tag 14. The kind has always been recorded. A CHECK
 * or FOREIGN KEY can share an index's name; replay must not erase the
 * wrong object just because it happened to be searched first. A UNIQUE
 * constraint and a UNIQUE index cannot share a name on one table. */
db_status_t db_replay_drop_constraint(db_t *db, db_table_t *t, int kind, const char *name)
{
    size_t i;
    for (i = 0; kind == DB_CONSTRAINT_INDEX && i < ds_vec_size(&t->indexes); i++) {
        db_index_t *ix;
        ix = secondary_at(t, i);
        if (strcmp(ix->name, name)) continue;
        ds_vec_erase(&t->indexes, i, NULL);
        db_index_free(db, ix);
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    for (i = 0; kind == DB_CONSTRAINT_CHECK && i < ds_vec_size(&t->checks); i++) {
        db_check_t check;
        if (strcmp(check_at(t, i)->name, name)) continue;
        ds_vec_erase(&t->checks, i, &check);
        db_free(db, check.name);
        db_free(db, check.text);
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    for (i = 0; kind == DB_CONSTRAINT_UNIQUE && i < ds_vec_size(&t->uniques); i++) {
        db_unique_t *u;
        u = unique_at(t, i);
        if (strcmp(u->name, name)) continue;
        if (db_unique_referenced(db, t, u)) break;
        ds_vec_erase(&t->uniques, i, NULL);
        db_unique_free(db, u);
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    for (i = 0; kind == DB_CONSTRAINT_FOREIGN && i < ds_vec_size(&t->foreign_keys); i++) {
        db_foreign_key_t *fk;
        fk = foreign_at(t, i);
        if (strcmp(fk->name, name)) continue;
        ds_vec_erase(&t->foreign_keys, i, NULL);
        db_foreign_key_free(db, fk);
        return DB_OK;
    }
    if (kind == DB_CONSTRAINT_UNIQUE && t->primary != DB_NONE) {
        /* The table's own key, dropped. */
        char pk[72];
        db_primary_name(t, pk);
        if (!strcmp(pk, name)) {
            demote_key(db, t);
            return DB_OK;
        }
    }
    return db_fail(db, DB_CORRUPT, 0, "invalid stored constraint change");
}
