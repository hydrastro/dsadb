#include "internal.h"
#include <stdio.h>

/* UNIQUE constraints over DSA Swiss maps keyed by the constrained cells.
 * Callers keep the maps in step with the primary-key map: entries are
 * removed while a slot still holds the row they were made from. */

void db_unique_tag(const db_unique_t *u, db_value_t *key)
{
    size_t i;
    if (!u->collated) return;
    for (i = 0; i < u->count; i++)
        if (u->collations[i] && key[i].type == DB_TEXT) key[i].zone = (short)(DB_COLLATE_TAG | u->collations[i]);
}

/* The key cells under the columns' collations, so that strings equal
 * under them are one key (F690). */
static void unique_collations(db_unique_t *u, const db_table_t *t)
{
    db_column_t *col;
    size_t i;
    u->collated = 0;
    for (i = 0; i < u->count; i++) {
        col = (db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, u->columns[i]);
        u->collations[i] = (unsigned char)(col->type == DB_TEXT ? col->collation : 0);
        if (u->collations[i]) u->collated = 1;
    }
}

static int unique_key(const db_unique_t *u, const db_value_t *row, db_value_t *key)
{
    size_t i;
    if (u->overlaps) return 0;
    for (i = 0; i < u->count; i++) {
        key[i] = row[u->columns[i]];
        if (key[i].type == DB_NULL && !u->nulls_not_distinct) return 0;
    }
    if (u->collated) db_unique_tag(u, key);
    return 1;
}

db_status_t db_unique_violation(db_t *db, const db_unique_t *u)
{
    char message[128];
    sprintf(message, "duplicate key violates %s constraint %.63s", u->primary ? "PRIMARY KEY" : "UNIQUE", u->name);
    return db_fail(db, DB_CONSTRAINT, 0, message);
}

/* flags: 1 NULLS NOT DISTINCT, 2 a UNIQUE index, 4 the PRIMARY KEY. */
db_status_t db_unique_add(db_t *db, db_table_t *t, const char *name, const size_t *columns,
                          size_t count, int flags)
{
    db_unique_t *u;
    db_status_t status;
    u = (db_unique_t *)db_calloc(db, 1, sizeof(*u));
    if (!u) return db_alloc_error(db);
    u->count = count;
    memcpy(u->columns, columns, count * sizeof(*columns));
    u->nulls_not_distinct = flags & 1;
    u->index = (flags >> 1) & 1;
    u->primary = (flags >> 2) & 1;
    u->overlaps = (flags >> 3) & 1;
    unique_collations(u, t);
    u->name = db_copy(db, name, strlen(name));
    status = u->name ? db_tuple_map_db(db, &u->map, &u->count, sizeof(size_t), DB_MAP_ROLE_UNIQUE) :
                       db_alloc_error(db);
    if (status == DB_OK && ds_vec_push(&t->uniques, &u) != DS_OK) {
        db_map_destroy(&u->map);
        status = db_alloc_error(db);
    }
    if (status != DB_OK) {
        db_free(db, u->name);
        db_free(db, u);
    }
    return status;
}

/* A PRIMARY KEY other than one INTEGER column is a UNIQUE map so flagged. */
db_unique_t *db_unique_primary(const db_table_t *t)
{
    db_unique_t *u;
    size_t i;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (u->primary) return u;
    }
    return NULL;
}

/* The slot holding the row's key, or NULL; NULL keys match nothing
 * unless NULLS NOT DISTINCT. */
size_t *db_unique_find(db_unique_t *u, const db_value_t *row)
{
    db_value_t key[DB_MAX_COLUMNS];
    return unique_key(u, row, key) ? (size_t *)db_map_get(&u->map, key) : NULL;
}

int db_has_primary(const db_table_t *t)
{
    return t->primary != DB_NONE || db_unique_primary(t);
}

int db_has_overlaps(const db_table_t *t)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->uniques); i++)
        if ((*(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i))->overlaps) return 1;
    return 0;
}

static int overlap_key(const db_unique_t *u, const db_value_t *row, db_value_t *key)
{
    size_t i;
    for (i = 0; i < u->count; i++) {
        key[i] = row[u->columns[i]];
        if (key[i].type == DB_NULL && !u->nulls_not_distinct) return 0;
    }
    return 1;
}

/* WITHOUT OVERLAPS: the rows at `written` (every row when NULL) against
 * the rows with the same key, whose periods [start, end) must not
 * overlap theirs. The written rows are chained by key, then one pass over
 * the table meets each of them. */
db_status_t db_overlaps_check(db_t *db, db_table_t *t, const db_unique_t *u, const size_t *written, size_t count)
{
    db_map_t heads;
    db_row_holder_t held;
    db_value_t key[DB_MAX_COLUMNS];
    const db_value_t *row, *other;
    size_t *next, *head, i, w, pos, at, width;
    db_status_t status;
    bool inserted;
    char message[160];
    if (!written) count = ds_vec_size(&t->rows);
    if (!count) return DB_OK;
    memset(&held, 0, sizeof(held));
    width = u->count;
    status = db_tuple_map_db(db, &heads, &width, sizeof(size_t), DB_MAP_ROLE_OTHER);
    if (status != DB_OK) return status;
    next = (size_t *)db_alloc(db, count * sizeof(*next));
    if (!next) {
        db_map_destroy(&heads);
        return db_alloc_error(db);
    }
    /* The heads' keys are the rows' own cells: evicted rows come back. */
    for (i = 0; status == DB_OK && i < count; i++) {
        row = db_row_get(db, t, db_slot(t, written ? written[i] : i));
        if (!row || !overlap_key(u, row, key)) continue;
        head = (size_t *)db_map_emplace(&heads, key, &inserted);
        if (!head) { status = db_alloc_error(db); break; }
        next[i] = inserted ? DB_NONE : *head;
        *head = i;
    }
    for (pos = 0; status == DB_OK && pos < ds_vec_size(&t->rows); pos++) {
        row = db_row_peek(db, t, db_slot(t, pos), &held);
        if (!row || !overlap_key(u, row, key)) continue;
        head = (size_t *)db_map_get(&heads, key);
        for (w = head ? *head : DB_NONE; w != DB_NONE; w = next[w]) {
            at = written ? written[w] : w;
            if (at == pos) continue;
            other = db_slot(t, at)->stored;
            if (db_compare_values(&row[t->period_start], &other[t->period_end]) < 0 &&
                db_compare_values(&other[t->period_start], &row[t->period_end]) < 0) {
                sprintf(message, "overlapping periods of one key violate %s constraint %.63s",
                        u->primary ? "PRIMARY KEY" : "UNIQUE", u->name);
                status = db_fail(db, DB_CONSTRAINT, 0, message);
                break;
            }
        }
    }
    db_row_holder_release(db, &held);
    db_free(db, next);
    db_map_destroy(&heads);
    return status == DB_OK ? db_row_fault_check(db) : status;
}

/* After a statement: the rows its journal entries from `mark` inserted or
 * updated, table by table, against the tables' WITHOUT OVERLAPS keys. */
db_status_t db_check_overlaps(db_t *db, size_t mark)
{
    db_change_t *e, *f;
    db_table_t *t;
    db_unique_t *u;
    ds_vec_t written;
    size_t i, j, k, n;
    db_status_t status;
    status = DB_OK;
    ds_vec_init(&written, sizeof(size_t), &db->context);
    n = ds_vec_size(&db->journal);
    for (i = mark; status == DB_OK && i < n; i++) {
        e = (db_change_t *)ds_vec_at(&db->journal, i);
        t = e->table;
        if ((e->kind != ST_INSERT && e->kind != ST_UPDATE) || !db_has_overlaps(t)) continue;
        /* Each table once, at its first entry. */
        for (j = mark; j < i; j++) {
            f = (db_change_t *)ds_vec_at(&db->journal, j);
            if (f->table == t && (f->kind == ST_INSERT || f->kind == ST_UPDATE)) break;
        }
        if (j < i) continue;
        ds_vec_clear(&written);
        for (j = i; status == DB_OK && j < n; j++) {
            f = (db_change_t *)ds_vec_at(&db->journal, j);
            if (f->table != t) continue;
            if (f->kind == ST_INSERT)
                for (k = 0; status == DB_OK && k < f->count; k++) {
                    size_t at;
                    at = f->first + k;
                    if (ds_vec_push(&written, &at) != DS_OK) status = db_alloc_error(db);
                }
            else if (f->kind == ST_UPDATE)
                for (k = 0; status == DB_OK && k < ds_vec_size(&f->items); k++)
                    if (ds_vec_push(&written, &((db_edit_t *)ds_vec_at(&f->items, k))->position) != DS_OK)
                        status = db_alloc_error(db);
        }
        /* NULL means every row to db_overlaps_check: nothing written, nothing to check. */
        for (k = 0; status == DB_OK && ds_vec_size(&written) && k < ds_vec_size(&t->uniques); k++) {
            u = *(db_unique_t **)ds_vec_at(&t->uniques, k);
            if (u->overlaps)
                status = db_overlaps_check(db, t, u, (const size_t *)ds_vec_data(&written), ds_vec_size(&written));
        }
    }
    ds_vec_destroy(&written);
    return status;
}

/* The INTEGER primary key's name: declared, or pk_table. */
void db_primary_name(const db_table_t *t, char *out)
{
    if (t->primary_name) strcpy(out, t->primary_name);
    else {
        strcpy(out, "pk_");
        strcat(out, db_bare_name(t->name));
    }
}

/* The integrity check: each map holds exactly the keys of the stored rows. */
db_status_t db_unique_verify(db_t *db, db_table_t *t)
{
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS];
    const db_value_t *row;
    db_row_holder_t held;
    size_t i, pos, n, *slot;
    memset(&held, 0, sizeof(held));
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        n = 0;
        for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
            row = db_row_peek(db, t, db_slot(t, pos), &held);
            if (!row || !unique_key(u, row, key)) continue;
            n++;
            slot = (size_t *)db_map_get(&u->map, key);
            if (!slot || *slot != pos) {
                db_row_holder_release(db, &held);
                return db_fail(db, DB_CORRUPT, 0, "UNIQUE map misses a row");
            }
        }
        if (db_map_size(&u->map) != n) {
            db_row_holder_release(db, &held);
            return db_fail(db, DB_CORRUPT, 0, "UNIQUE map holds stale keys");
        }
    }
    db_row_holder_release(db, &held);
    return db_row_fault_check(db);
}

void db_unique_free(db_t *db, db_unique_t *u)
{
    db_map_destroy(&u->map);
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
    unique_collations(u, t);
    if (db_map_reserve(&u->map, ds_vec_size(&t->rows) - t->holes) != DS_OK) return db_alloc_error(db);
    /* The map keeps the rows' own cells: evicted rows come back. */
    for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
        row = db_row_get(db, t, db_slot(t, pos));
        if (!row || !unique_key(u, row, key)) continue;
        rc = db_map_insert(&u->map, key, &pos);
        if (rc == DS_EXISTS) return db->row_fault != DB_OK ? db_row_fault_check(db) : db_unique_violation(db, u);
        if (rc != DS_OK) return db_alloc_error(db);
    }
    return db_row_fault_check(db);
}

void db_unique_destroy(db_t *db, db_table_t *t)
{
    db_unique_t *u;
    size_t i;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        db_map_destroy(&u->map);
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
    db_map_t seen;
    db_value_t key[DB_MAX_COLUMNS], **rows;
    size_t i, j, n, keep;
    ds_status_t rc;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        status = db_tuple_map_db(db, &seen, &u->count, 0, DB_MAP_ROLE_OTHER);
        if (status != DB_OK) return status;
        rows = (db_value_t **)ds_vec_data(pending);
        n = ds_vec_size(pending);
        for (j = keep = 0; j < n; j++) {
            rc = DS_OK;
            if (unique_key(u, rows[j], key)) {
                rc = db_map_contains(&u->map, key) ? DS_EXISTS : db_map_insert(&seen, key, NULL);
                if (rc != DS_OK && rc != DS_EXISTS) {
                    db_map_destroy(&seen);
                    return db_alloc_error(db);
                }
            }
            if (rc == DS_EXISTS && !skip) {
                db_map_destroy(&seen);
                return db_unique_violation(db, u);
            }
            if (rc == DS_EXISTS) db_row_destroy(db, rows[j], ds_vec_size(&t->columns));
            else rows[keep++] = rows[j];
        }
        ds_vec_resize(pending, keep, NULL);
        db_map_destroy(&seen);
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
        if (db_map_reserve(&u->map, db_map_size(&u->map) + extra) != DS_OK)
            return db_alloc_error(db);
    }
    return ds_vec_size(&t->indexes) || t->build ? db_index_reserve(db, t, ds_vec_size(&t->rows) + extra, extra) : DB_OK;
}

/* After db_unique_check and db_unique_reserve: cannot fail. */
void db_unique_publish(db_table_t *t, const db_value_t *row, size_t position)
{
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS];
    size_t i;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (unique_key(u, row, key)) db_map_insert(&u->map, key, &position);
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
        rc = db_map_insert(&u->map, key, &position);
        if (rc != DS_OK && rc != DS_EXISTS) {
            db_map_compact(&u->map);
            rc = db_map_insert(&u->map, key, &position);
        }
        if (rc == DS_OK) continue;
        for (j = 0; j < i; j++) {
            db_unique_t *other;
            other = *(db_unique_t **)ds_vec_at(&t->uniques, j);
            if (unique_key(other, row, key)) db_map_remove(&other->map, key, NULL);
        }
        return rc == DS_EXISTS ? db_unique_violation(db, u) : db_alloc_error(db);
    }
    if (ds_vec_size(&t->indexes) || t->build) {
        db_status_t status;
        status = db_index_insert(db, t, row, position);
        if (status != DB_OK) {
            for (i = 0; i < ds_vec_size(&t->uniques); i++) {
                u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
                if (unique_key(u, row, key)) db_map_remove(&u->map, key, NULL);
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
        if (unique_key(u, row, key)) db_map_remove(&u->map, key, NULL);
    }
    db_index_unlink(t, row, position);
}

/* The same value in the same form, bit for bit, so a map's hash and
 * equality read the same of it. Kinds not taken apart here count as
 * changed. */
int db_cell_identical(const db_value_t *a, const db_value_t *b)
{
    if (a->type != b->type || a->zone != b->zone) return 0;
    if (a->type == DB_NULL) return 1;
    if (a->type == DB_INTEGER || a->type == DB_BOOLEAN) return a->u.basic.integer == b->u.basic.integer;
    if (db_is_string(a->type))
        return a->u.basic.integer == b->u.basic.integer && a->u.basic.text.size == b->u.basic.text.size &&
               (!a->u.basic.text.size || !memcmp(a->u.basic.text.data, b->u.basic.text.data, a->u.basic.text.size));
    if (db_is_wide(a->type)) return !memcmp(&a->u.num, &b->u.num, sizeof(a->u.num));
    return 0;
}

/* A map keeps its keys' values, a string's pointing into its row: a key
 * stays as it is when the row's new version replaces the old one if its
 * values are held whole (numbers, booleans) or its strings are the old
 * version's own, which an UPDATE's new version shares (db_updated_row). */
static int unique_same(const db_unique_t *u, const db_value_t *a, const db_value_t *b)
{
    size_t i;
    const db_value_t *x, *y;
    if (u->overlaps) return 0;
    for (i = 0; i < u->count; i++) {
        x = &a[u->columns[i]];
        y = &b[u->columns[i]];
        if (db_is_string(x->type) && x->u.basic.text.data != y->u.basic.text.data) return 0;
        if (!db_cell_identical(x, y)) return 0;
    }
    return 1;
}

/* An update of the row at position from `row` to `other` (or back): the
 * keys of `row` out of the maps and indexes whose cells `other` changes;
 * an unchanged key of numbers keeps its entry, as an index's hash does. */
void db_unique_remove_changed(db_table_t *t, const db_value_t *row, const db_value_t *other, size_t position)
{
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS];
    size_t i;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (!unique_same(u, row, other) && unique_key(u, row, key)) db_map_remove(&u->map, key, NULL);
    }
    db_index_unlink_changed(t, row, other, position);
}

/* As db_unique_insert, for the maps and indexes whose cells changed from
 * `other` to `row`: what db_unique_remove_changed took out. */
db_status_t db_unique_insert_changed(db_t *db, db_table_t *t, const db_value_t *row, const db_value_t *other,
                                     size_t position)
{
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS];
    size_t i, j;
    ds_status_t rc;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (unique_same(u, row, other) || !unique_key(u, row, key)) continue;
        rc = db_map_insert(&u->map, key, &position);
        if (rc != DS_OK && rc != DS_EXISTS) {
            db_map_compact(&u->map);
            rc = db_map_insert(&u->map, key, &position);
        }
        if (rc == DS_OK) continue;
        for (j = 0; j < i; j++) {
            db_unique_t *taken;
            taken = *(db_unique_t **)ds_vec_at(&t->uniques, j);
            if (!unique_same(taken, row, other) && unique_key(taken, row, key)) db_map_remove(&taken->map, key, NULL);
        }
        return rc == DS_EXISTS ? db_unique_violation(db, u) : db_alloc_error(db);
    }
    if (ds_vec_size(&t->indexes) || t->build) {
        db_status_t status;
        status = db_index_reserve(db, t, position + 1, 1);
        if (status == DB_OK) db_index_link_changed(t, row, other, position);
        else {
            for (i = 0; i < ds_vec_size(&t->uniques); i++) {
                u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
                if (!unique_same(u, row, other) && unique_key(u, row, key)) db_map_remove(&u->map, key, NULL);
            }
            return status;
        }
    }
    return DB_OK;
}

/* Do rows a and b share a key: the primary key, or a UNIQUE one's? */
int db_unique_same_key(const db_table_t *t, const db_value_t *a, const db_value_t *b)
{
    db_unique_t *u;
    db_value_t x[DB_MAX_COLUMNS], y[DB_MAX_COLUMNS];
    db_key_t ka, kb;
    size_t i;
    if (t->primary != DB_NONE && db_primary_key(&a[t->primary], &ka) && db_primary_key(&b[t->primary], &kb) &&
        db_key_compare(&ka, &kb) == 0)
        return 1;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (unique_key(u, a, x) && unique_key(u, b, y) && u->map.equal(x, y, u->map.user)) return 1;
    }
    return 0;
}

static int same_cell(const db_value_t *a, const db_value_t *b)
{
    if ((a->type == DB_NULL) != (b->type == DB_NULL)) return 0;
    return a->type == DB_NULL || !db_compare_values(a, b);
}

/* Does a row's new version keep every key of its old one, the primary
 * key's and each UNIQUE key's columns? PostgreSQL's test for an UPDATE
 * that locks FOR NO KEY UPDATE rather than FOR UPDATE: what a foreign
 * key's FOR KEY SHARE does not wait for. */
int db_unique_keys_kept(const db_table_t *t, const db_value_t *before, const db_value_t *after)
{
    const db_unique_t *u;
    size_t i, j;
    if (!before || !after) return 0;
    if (t->primary != DB_NONE && !same_cell(&before[t->primary], &after[t->primary])) return 0;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        for (j = 0; j < u->count; j++)
            if (!same_cell(&before[u->columns[j]], &after[u->columns[j]])) return 0;
    }
    return 1;
}

/* The hashes of a row's keys (its primary key's, then each UNIQUE key's
 * that has no NULL), each mixed with its key's place: rows with a key in
 * common share a hash (concurrency.c's key holds look them up so). At
 * most room; returns how many. */
size_t db_unique_key_hashes(const db_table_t *t, const db_value_t *row, unsigned long *out, size_t room)
{
    db_value_t key[DB_MAX_COLUMNS];
    db_key_t k;
    size_t i, b, n;
    unsigned long h;
    n = 0;
    if (t->primary != DB_NONE && n < room && db_primary_key(&row[t->primary], &k)) {
        for (h = 2166136261UL, b = 0; b < sizeof(k.bytes); b++) h = ((h ^ k.bytes[b]) * 16777619UL) & 0xFFFFFFFFUL;
        out[n++] = h;
    }
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques) && n < room; i++) {
        const db_unique_t *u;
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (!unique_key(u, row, key)) continue;
        out[n++] = (u->map.hash(key, u->map.user) * 0x9E3779B1UL + (unsigned long)(i + 1)) & 0xFFFFFFFFUL;
    }
    return n;
}

void db_unique_repoint(db_table_t *t, const db_value_t *row, size_t from, size_t to)
{
    db_unique_t *u;
    db_value_t key[DB_MAX_COLUMNS];
    size_t i, *slot;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (!unique_key(u, row, key)) continue;
        slot = (size_t *)db_map_get(&u->map, key);
        if (slot) *slot = to;
    }
    db_index_repoint(t, row, from, to);
}

/* TRUNCATE: fresh empty maps go in; the old ones wait for commit or undo. */
db_status_t db_unique_swap_empty(db_t *db, db_table_t *t, db_map_t **old)
{
    db_unique_t *u;
    db_map_t *maps;
    size_t i, n;
    db_status_t status;
    *old = NULL;
    n = ds_vec_size(&t->uniques);
    if (!n) return DB_OK;
    maps = (db_map_t *)db_calloc(db, n, sizeof(*maps));
    if (!maps) return db_alloc_error(db);
    for (i = 0; i < n; i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        status = db_tuple_map_db(db, &maps[i], &u->count, sizeof(size_t), DB_MAP_ROLE_UNIQUE);
        if (status != DB_OK) {
            while (i--) db_map_destroy(&maps[i]);
            db_free(db, maps);
            return status;
        }
    }
    for (i = 0; i < n; i++) {
        db_map_t swap;
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        swap = u->map; u->map = maps[i]; maps[i] = swap;
    }
    *old = maps;
    return DB_OK;
}

/* COMMIT frees the `count` maps saved at TRUNCATE, however many UNIQUE
 * constraints later statements added or dropped; undo runs after those
 * statements were undone, so the counts agree again. */
void db_unique_restore(db_t *db, db_table_t *t, db_map_t *old, size_t count, int keep_current)
{
    db_unique_t *u;
    size_t i;
    if (!old) return;
    if (keep_current) {
        for (i = 0; i < count; i++) db_map_destroy(&old[i]);
        db_free(db, old);
        return;
    }
    for (i = 0; i < count; i++) {
        if (i >= ds_vec_size(&t->uniques)) { db_map_destroy(&old[i]); continue; }
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        db_map_destroy(&u->map);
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
