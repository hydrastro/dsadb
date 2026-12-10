#include "internal.h"
#include <stdio.h>

/* ALTER TABLE ... ADD [CONSTRAINT name] CHECK | UNIQUE | FOREIGN KEY and
 * ALTER TABLE ... DROP CONSTRAINT name. Each is one journal entry whose
 * `constraint` names the kind. ADD checks the rows the table holds before
 * it keeps the constraint, and its entry lists what it added (for the
 * log). DROP keeps the removed constraint in its entry, with its place at
 * `first`, until COMMIT frees it or undo puts it back. A CREATE TABLE log
 * record carries the table's constraints at commit, so a table created in
 * the current transaction takes no constraint changes. */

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

int db_has_constraint(const db_table_t *t, const char *name)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->checks); i++) if (!strcmp(check_at(t, i)->name, name)) return 1;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) if (!strcmp(unique_at(t, i)->name, name)) return 1;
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
    db_value_t *row;
    size_t pos;
    db_status_t status;
    db = s->db;
    t = s->table;
    rules = NULL;
    def = (db_check_def_t *)ds_vec_at(&s->check_defs, 0);
    check.name = db_copy(db, def->name, strlen(def->name));
    check.text = db_copy(db, def->text, strlen(def->text));
    ds_vec_init(&change->items, sizeof(db_check_t), &db->context);
    if (!check.name || !check.text || ds_vec_reserve(&change->items, 1) != DS_OK ||
        ds_vec_push(&t->checks, &check) != DS_OK) {
        db_free(db, check.name);
        db_free(db, check.text);
        ds_vec_destroy(&change->items);
        return db_alloc_error(db);
    }
    /* The table's own UPDATE compiles every CHECK, the new one included. */
    status = db_rules_statement(db, t, &rules);
    for (pos = 0; status == DB_OK && pos < ds_vec_size(&t->rows); pos++) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        row = db_slot(t, pos)->row;
        if (row) status = db_check_row(rules, row);
    }
    db_finalize(rules);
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

static db_status_t add_unique(db_stmt_t *s, db_change_t *change)
{
    db_t *db;
    db_table_t *t;
    db_unique_def_t *def;
    db_unique_t *u;
    db_status_t status;
    db = s->db;
    t = s->table;
    def = (db_unique_def_t *)ds_vec_at(&s->unique_defs, 0);
    ds_vec_init(&change->items, sizeof(db_unique_t *), &db->context);
    if (ds_vec_reserve(&change->items, 1) != DS_OK) return db_alloc_error(db);
    status = db_unique_add(db, t, def->name, def->index, def->count, def->nulls_not_distinct);
    if (status != DB_OK) { ds_vec_destroy(&change->items); return status; }
    u = unique_at(t, ds_vec_size(&t->uniques) - 1);
    status = db_unique_fill(db, t, u);
    if (status != DB_OK) {
        ds_vec_pop(&t->uniques, NULL);
        db_unique_free(db, u);
        ds_vec_destroy(&change->items);
        return status;
    }
    ds_vec_push(&change->items, &u);
    change->constraint = DB_CONSTRAINT_UNIQUE;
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
    ds_vec_push(&change->items, &fk);
    change->constraint = DB_CONSTRAINT_FOREIGN;
    return DB_OK;
}

db_status_t db_add_constraint(db_stmt_t *s, db_change_t *change)
{
    db_status_t status;
    status = refuse_new_table(s->db, s->table);
    if (status != DB_OK) return status;
    change->table = s->table;
    change->name = s->table->name;
    if (ds_vec_size(&s->check_defs)) return add_check(s, change);
    if (ds_vec_size(&s->unique_defs)) return add_unique(s, change);
    return add_foreign(s, change);
}

db_status_t db_drop_constraint(db_stmt_t *s, db_change_t *change)
{
    db_t *db;
    db_table_t *t;
    const char *name;
    char pk[70];
    size_t i;
    db_status_t status;
    db = s->db;
    t = s->table;
    name = s->constraint_name;
    status = refuse_new_table(db, t);
    if (status != DB_OK) return status;
    change->table = t;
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
        if (strcmp(u->name, name)) continue;
        if (db_unique_referenced(db, t, u))
            return db_fail(db, DB_CONSTRAINT, 0, "a foreign key references this UNIQUE constraint");
        ds_vec_init(&change->items, sizeof(db_unique_t *), &db->context);
        if (ds_vec_reserve(&change->items, 1) != DS_OK) return db_alloc_error(db);
        ds_vec_erase(&t->uniques, i, NULL);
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
    strcpy(pk, "pk_");
    strcat(pk, t->name);
    if (t->primary != DB_NONE && !strcmp(pk, name))
        return db_fail(db, DB_CONSTRAINT, 0, "the primary key cannot be dropped");
    return db_fail(db, DB_NOT_FOUND, 0, "unknown constraint");
}

/* Reverse order guarantees an added constraint is last again, and a
 * removed one's vector kept the capacity to take it back. */
void db_undo_constraint(db_t *db, db_change_t *change)
{
    db_table_t *t;
    t = change->table;
    if (change->kind == ST_ADD_CONSTRAINT) {
        if (change->constraint == DB_CONSTRAINT_CHECK) {
            db_check_t check;
            ds_vec_pop(&t->checks, &check);
            db_free(db, check.name);
            db_free(db, check.text);
        } else if (change->constraint == DB_CONSTRAINT_UNIQUE) {
            db_unique_t *u;
            ds_vec_pop(&t->uniques, &u);
            db_unique_free(db, u);
        } else {
            db_foreign_key_t *fk;
            ds_vec_pop(&t->foreign_keys, &fk);
            db_foreign_key_free(db, fk);
        }
    } else if (change->constraint == DB_CONSTRAINT_CHECK)
        (void)ds_vec_insert(&t->checks, change->first, ds_vec_at(&change->items, 0));
    else if (change->constraint == DB_CONSTRAINT_UNIQUE)
        (void)ds_vec_insert(&t->uniques, change->first, ds_vec_at(&change->items, 0));
    else (void)ds_vec_insert(&t->foreign_keys, change->first, ds_vec_at(&change->items, 0));
    if (change->constraint != DB_CONSTRAINT_FOREIGN) t->version = ++db->layout_epoch;
}

/* COMMIT frees what DROP removed; the table owns what ADD added. */
void db_finish_constraint(db_t *db, db_change_t *change, int commit)
{
    if (change->kind != ST_DROP_CONSTRAINT || !commit || !change->items.data || !ds_vec_size(&change->items))
        return;
    if (change->constraint == DB_CONSTRAINT_CHECK) {
        db_check_t *check;
        check = (db_check_t *)ds_vec_at(&change->items, 0);
        db_free(db, check->name);
        db_free(db, check->text);
    } else if (change->constraint == DB_CONSTRAINT_UNIQUE)
        db_unique_free(db, *(db_unique_t **)ds_vec_at(&change->items, 0));
    else db_foreign_key_free(db, *(db_foreign_key_t **)ds_vec_at(&change->items, 0));
}

/* Log replay of tag 13. */
db_status_t db_replay_constraint(db_t *db, db_table_t *t, int kind, const char *name, const char *text,
                                 const char *parent, const size_t *columns, const size_t *parent_columns,
                                 size_t count, int flags)
{
    db_status_t status;
    if (db_has_constraint(t, name)) return db_fail(db, DB_CORRUPT, 0, "duplicate stored constraint");
    if (kind == DB_CONSTRAINT_CHECK) {
        db_check_t check;
        if (ds_vec_size(&t->checks) == DB_MAX_CHECKS) return db_fail(db, DB_CORRUPT, 0, "too many stored CHECKs");
        check.name = db_copy(db, name, strlen(name));
        check.text = db_copy(db, text, strlen(text));
        if (!check.name || !check.text || ds_vec_push(&t->checks, &check) != DS_OK) {
            db_free(db, check.name);
            db_free(db, check.text);
            return db_alloc_error(db);
        }
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    if (kind == DB_CONSTRAINT_UNIQUE) {
        db_unique_t *u;
        if (ds_vec_size(&t->uniques) == DB_MAX_UNIQUES) return db_fail(db, DB_CORRUPT, 0, "too many stored UNIQUEs");
        status = db_unique_add(db, t, name, columns, count, flags);
        if (status != DB_OK) return status;
        u = unique_at(t, ds_vec_size(&t->uniques) - 1);
        status = db_unique_fill(db, t, u);
        if (status != DB_OK) {
            ds_vec_pop(&t->uniques, NULL);
            db_unique_free(db, u);
            return status == DB_CONSTRAINT ? db_fail(db, DB_CORRUPT, 0, "stored rows violate a UNIQUE") : status;
        }
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    if (ds_vec_size(&t->foreign_keys) == DB_MAX_FOREIGN_KEYS)
        return db_fail(db, DB_CORRUPT, 0, "too many stored foreign keys");
    return db_foreign_key_load(db, t, name, parent, columns, parent_columns, count, flags & 7,
                               (flags >> 3) & 7, (flags >> 6) & 1);
}

/* Log replay of tag 14. */
db_status_t db_replay_drop_constraint(db_t *db, db_table_t *t, const char *name)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->checks); i++) {
        db_check_t check;
        if (strcmp(check_at(t, i)->name, name)) continue;
        ds_vec_erase(&t->checks, i, &check);
        db_free(db, check.name);
        db_free(db, check.text);
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        db_unique_t *u;
        u = unique_at(t, i);
        if (strcmp(u->name, name)) continue;
        if (db_unique_referenced(db, t, u)) break;
        ds_vec_erase(&t->uniques, i, NULL);
        db_unique_free(db, u);
        t->version = ++db->layout_epoch;
        return DB_OK;
    }
    for (i = 0; i < ds_vec_size(&t->foreign_keys); i++) {
        db_foreign_key_t *fk;
        fk = foreign_at(t, i);
        if (strcmp(fk->name, name)) continue;
        ds_vec_erase(&t->foreign_keys, i, NULL);
        db_foreign_key_free(db, fk);
        return DB_OK;
    }
    return db_fail(db, DB_CORRUPT, 0, "invalid stored constraint change");
}
