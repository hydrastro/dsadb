#include "internal.h"
#include <stdio.h>

/* UNIQUE constraints over DSA Swiss maps keyed by the constrained cells.
 * Callers keep the maps in step with the primary-key map: entries are
 * removed while a slot still holds the row they were made from. */

static int unique_key(const db_unique_t *u, const db_value_t *row, db_value_t *key)
{
    size_t i;
    for (i = 0; i < u->count; i++) {
        key[i] = row[u->columns[i]];
        if (key[i].type == DB_NULL && !u->nulls_not_distinct) return 0;
    }
    return 1;
}

static db_status_t violation(db_t *db, const db_unique_t *u)
{
    char message[128];
    sprintf(message, "duplicate key violates UNIQUE constraint %.63s", u->name);
    return db_fail(db, DB_CONSTRAINT, 0, message);
}

db_status_t db_unique_add(db_t *db, db_table_t *t, const char *name, const size_t *columns,
                          size_t count, int nulls_not_distinct)
{
    db_unique_t *u;
    db_status_t status;
    u = (db_unique_t *)db_calloc(db, 1, sizeof(*u));
    if (!u) return db_alloc_error(db);
    u->count = count;
    memcpy(u->columns, columns, count * sizeof(*columns));
    u->nulls_not_distinct = nulls_not_distinct;
    u->name = db_copy(db, name, strlen(name));
    status = u->name ? db_tuple_map_db(db, &u->map, &u->count, sizeof(size_t)) : db_alloc_error(db);
    if (status == DB_OK && ds_vec_push(&t->uniques, &u) != DS_OK) {
        ds_swiss_map_destroy(&u->map);
        status = db_alloc_error(db);
    }
    if (status != DB_OK) {
        db_free(db, u->name);
        db_free(db, u);
    }
    return status;
}

/* The integrity check: each map holds exactly the keys of the stored rows. */
db_status_t db_unique_verify(db_t *db, db_table_t *t)
{
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS], *row;
    size_t i, pos, n, *slot;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        n = 0;
        for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
            row = db_slot(t, pos)->row;
            if (!row || !unique_key(u, row, key)) continue;
            n++;
            slot = (size_t *)ds_swiss_map_get(&u->map, key);
            if (!slot || *slot != pos) return db_fail(db, DB_CORRUPT, 0, "UNIQUE map misses a row");
        }
        if (ds_swiss_map_size(&u->map) != n) return db_fail(db, DB_CORRUPT, 0, "UNIQUE map holds stale keys");
    }
    return DB_OK;
}

void db_unique_free(db_t *db, db_unique_t *u)
{
    ds_swiss_map_destroy(&u->map);
    db_free(db, u->name);
    db_free(db, u);
}

/* ALTER TABLE ... ADD UNIQUE: index the rows the table holds. A repeated
 * key is a violation. */
db_status_t db_unique_fill(db_t *db, db_table_t *t, db_unique_t *u)
{
    db_value_t key[DB_MAX_COLUMNS], *row;
    size_t pos;
    ds_status_t rc;
    if (ds_swiss_map_reserve(&u->map, ds_vec_size(&t->rows) - t->holes) != DS_OK) return db_alloc_error(db);
    for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
        row = db_slot(t, pos)->row;
        if (!row || !unique_key(u, row, key)) continue;
        rc = ds_swiss_map_insert(&u->map, key, &pos);
        if (rc == DS_EXISTS) return violation(db, u);
        if (rc != DS_OK) return db_alloc_error(db);
    }
    return DB_OK;
}

void db_unique_destroy(db_t *db, db_table_t *t)
{
    db_unique_t *u;
    size_t i;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        ds_swiss_map_destroy(&u->map);
        db_free(db, u->name);
        db_free(db, u);
    }
    ds_vec_destroy(&t->uniques);
}

/* Staged INSERT rows against the stored keys and each other. With skip
 * (ON CONFLICT DO NOTHING) conflicting rows leave the batch instead. */
db_status_t db_unique_check(db_t *db, db_table_t *t, ds_vec_t *pending, int skip)
{
    db_unique_t *u;
    ds_swiss_map_t seen;
    db_value_t key[DB_MAX_COLUMNS], **rows;
    size_t i, j, n, keep;
    ds_status_t rc;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        status = db_tuple_map_db(db, &seen, &u->count, 0);
        if (status != DB_OK) return status;
        rows = (db_value_t **)ds_vec_data(pending);
        n = ds_vec_size(pending);
        for (j = keep = 0; j < n; j++) {
            rc = DS_OK;
            if (unique_key(u, rows[j], key)) {
                rc = ds_swiss_map_contains(&u->map, key) ? DS_EXISTS : ds_swiss_map_insert(&seen, key, NULL);
                if (rc != DS_OK && rc != DS_EXISTS) {
                    ds_swiss_map_destroy(&seen);
                    return db_alloc_error(db);
                }
            }
            if (rc == DS_EXISTS && !skip) {
                ds_swiss_map_destroy(&seen);
                return violation(db, u);
            }
            if (rc == DS_EXISTS) db_row_destroy(db, rows[j], ds_vec_size(&t->columns));
            else rows[keep++] = rows[j];
        }
        ds_vec_resize(pending, keep, NULL);
        ds_swiss_map_destroy(&seen);
    }
    return DB_OK;
}

/* Room for `extra` more keys in every map, and for as many more row
 * slots in the secondary indexes. */
db_status_t db_unique_reserve(db_t *db, db_table_t *t, size_t extra)
{
    db_unique_t *u;
    size_t i;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (ds_swiss_map_reserve(&u->map, ds_swiss_map_size(&u->map) + extra) != DS_OK)
            return db_alloc_error(db);
    }
    return ds_vec_size(&t->indexes) ? db_index_reserve(db, t, ds_vec_size(&t->rows) + extra, extra) : DB_OK;
}

/* After db_unique_check and db_unique_reserve: cannot fail. */
void db_unique_publish(db_table_t *t, const db_value_t *row, size_t position)
{
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS];
    size_t i;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (unique_key(u, row, key)) ds_swiss_map_insert(&u->map, key, &position);
    }
    db_index_link(t, row, position);
}

/* One row; on a duplicate the row is in no map. Compaction reclaims the
 * tombstones of earlier removals before allocation is attempted again. */
db_status_t db_unique_insert(db_t *db, db_table_t *t, const db_value_t *row, size_t position)
{
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS];
    size_t i, j;
    ds_status_t rc;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (!unique_key(u, row, key)) continue;
        rc = ds_swiss_map_insert(&u->map, key, &position);
        if (rc != DS_OK && rc != DS_EXISTS) {
            ds_swiss_map_compact(&u->map);
            rc = ds_swiss_map_insert(&u->map, key, &position);
        }
        if (rc == DS_OK) continue;
        for (j = 0; j < i; j++) {
            db_unique_t *other;
            other = *(db_unique_t **)ds_vec_at(&t->uniques, j);
            if (unique_key(other, row, key)) ds_swiss_map_remove(&other->map, key, NULL);
        }
        return rc == DS_EXISTS ? violation(db, u) : db_alloc_error(db);
    }
    if (ds_vec_size(&t->indexes)) {
        db_status_t status;
        status = db_index_insert(db, t, row, position);
        if (status != DB_OK) {
            for (i = 0; i < ds_vec_size(&t->uniques); i++) {
                u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
                if (unique_key(u, row, key)) ds_swiss_map_remove(&u->map, key, NULL);
            }
            return status;
        }
    }
    return DB_OK;
}

void db_unique_remove(db_table_t *t, const db_value_t *row, size_t position)
{
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS];
    size_t i;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (unique_key(u, row, key)) ds_swiss_map_remove(&u->map, key, NULL);
    }
    db_index_unlink(t, row, position);
}

void db_unique_repoint(db_table_t *t, const db_value_t *row, size_t from, size_t to)
{
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS];
    size_t i, *slot;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (!unique_key(u, row, key)) continue;
        slot = (size_t *)ds_swiss_map_get(&u->map, key);
        if (slot) *slot = to;
    }
    db_index_repoint(t, row, from, to);
}

/* TRUNCATE: fresh empty maps go in; the old ones wait for commit or undo. */
db_status_t db_unique_swap_empty(db_t *db, db_table_t *t, ds_swiss_map_t **old)
{
    db_unique_t *u;
    ds_swiss_map_t *maps;
    size_t i, n;
    db_status_t status;
    *old = NULL;
    n = ds_vec_size(&t->uniques);
    if (!n) return DB_OK;
    maps = (ds_swiss_map_t *)db_calloc(db, n, sizeof(*maps));
    if (!maps) return db_alloc_error(db);
    for (i = 0; i < n; i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        status = db_tuple_map_db(db, &maps[i], &u->count, sizeof(size_t));
        if (status != DB_OK) {
            while (i--) ds_swiss_map_destroy(&maps[i]);
            db_free(db, maps);
            return status;
        }
    }
    for (i = 0; i < n; i++) {
        ds_swiss_map_t swap;
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        swap = u->map; u->map = maps[i]; maps[i] = swap;
    }
    *old = maps;
    return DB_OK;
}

/* COMMIT frees the `count` maps saved at TRUNCATE, however many UNIQUE
 * constraints later statements added or dropped; undo runs after those
 * statements were undone, so the counts agree again. */
void db_unique_restore(db_t *db, db_table_t *t, ds_swiss_map_t *old, size_t count, int keep_current)
{
    db_unique_t *u;
    size_t i;
    if (!old) return;
    if (keep_current) {
        for (i = 0; i < count; i++) ds_swiss_map_destroy(&old[i]);
        db_free(db, old);
        return;
    }
    for (i = 0; i < count; i++) {
        if (i >= ds_vec_size(&t->uniques)) { ds_swiss_map_destroy(&old[i]); continue; }
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        ds_swiss_map_destroy(&u->map);
        u->map = old[i];
    }
    db_free(db, old);
}

int db_unique_uses(const db_table_t *t, size_t column)
{
    const db_unique_t *u;
    size_t i, j;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        for (j = 0; j < u->count; j++) if (u->columns[j] == column) return 1;
    }
    return 0;
}

/* DROP COLUMN moves later columns down by one; its undo moves them back. */
void db_unique_shift(db_table_t *t, size_t column, int delta)
{
    db_unique_t *u;
    size_t i, j;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        for (j = 0; j < u->count; j++)
            if (u->columns[j] >= column + (delta < 0)) u->columns[j] = (size_t)((long)u->columns[j] + delta);
    }
}
