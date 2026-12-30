#include "internal.h"
#include "jsonb.h"
#include <stdio.h>

/* DEFAULT for a column whose default is an expression (a marked NULL,
 * DB_DEFAULT_EXPRESSION): its value for this row. */
db_status_t db_default_marked(db_stmt_t *s, const db_column_t *col, db_value_t *v)
{
    if (v->type != DB_NULL || v->zone != DB_DEFAULT_EXPRESSION || !db_expression_default(col)) return DB_OK;
    return db_computed_default(s, col, v);
}

int db_can_assign_type(int source, int target)
{
    /* A datetime is stored with or without a time zone by converting
     * through the session's zone (9.2); comparisons do not mix them. */
    if (db_is_collection(source) || db_is_collection(target)) return db_collection_assignable(source, target);
    return source == target || (db_is_numeric(source) && db_is_numeric(target)) ||
           (source == DB_DATE && (target == DB_TIMESTAMP || target == DB_TIMESTAMP_TZ)) ||
           (db_zoneless(source) == db_zoneless(target) && db_is_temporal(source) && db_is_temporal(target)) ||
           /* Either interval class into PostgreSQL's interval. */
           (db_is_interval(source) && target == DB_INTERVAL);
}

/* PostgreSQL's assignment casts that narrow a datetime: a timestamp into
 * a DATE or TIME column (its date or time of day, in the session's zone
 * when it has one), and a timestamp with a time zone into a TIME WITH
 * TIME ZONE column. */
static int narrows_datetime(int source, int target)
{
    return db_zoneless(source) == DB_TIMESTAMP && db_is_temporal(source) &&
           (target == DB_DATE || target == DB_TIME || (target == DB_TIME_TZ && source == DB_TIMESTAMP_TZ));
}

/* Store assignment (INSERT, UPDATE, SET, RETURN) also takes a document
 * into a string column, as its text, and a string into a JSONB column, as
 * the document it reads as: PostgreSQL's assignment casts between jsonb
 * and its json and text, json columns being strings here. A string and a
 * record go into each other's columns likewise (record_in, record_out),
 * and a timestamp into a DATE or TIME column (narrows_datetime).
 * Comparisons and calls do not. */
int db_can_store_type(int source, int target)
{
    return db_can_assign_type(source, target) || (source == DB_JSONB && target == DB_TEXT) ||
           (source == DB_TEXT && target == DB_JSONB) || (source == DB_TEXT && target == DB_RECORD) ||
           (source == DB_RECORD && target == DB_TEXT) || narrows_datetime(source, target);
}

/* Comparable or unifiable types: assignable one way or the other, and not
 * one datetime with a time zone and one without. */
int db_comparable_types(int a, int b)
{
    if (db_is_collection(a) || db_is_collection(b)) return db_collection_comparable(a, b);
    if (db_is_temporal(a) && db_is_temporal(b) && db_has_zone(a) != db_has_zone(b)) return 0;
    return a == b || db_can_assign_type(a, b) || db_can_assign_type(b, a);
}

db_status_t db_copy_cell(db_t *db, const db_column_t *column,
                         const db_value_t *source, db_value_t *target)
{
    size_t bytes, length, padding, excess, i;
    char *data, normal[DB_PG_TEXT];
    db_value_t written;
    if (source->type == DB_INTEGER && column->type == DB_INTEGER && !column->smallint) {
        /* The common case, as the general path below takes it. */
        *target = *source;
        return DB_OK;
    }
    if (column->type == DB_BIGINT && db_bigint_copy(source, target)) return DB_OK;
    if (source->type == DB_NULL && column->not_null) {
        /* The relation is the statement's (db_violation_relation). */
        char message[120];
        sprintf(message, "null value in column \"%.63s\" violates not-null constraint",
                column->name ? column->name : "");
        return db_violation(db, "23502", message, NULL, NULL, column->name, NULL);
    }
    if (db_is_numeric(source->type) && db_is_numeric(column->type) &&
        (db_is_wide(source->type) || db_is_wide(column->type) || source->type != column->type))
        return db_numeric_assign(db,column,source,target);
    if (db_is_temporal(source->type) &&
        (db_can_assign_type(source->type, column->type) || narrows_datetime(source->type, column->type))) {
        db_value_t moved;
        db_status_t status;
        moved = *source;
        if (db_has_zone(column->type) && !db_has_zone(source->type)) {
            /* A local datetime is read in the session's time zone. */
            status = db_zone_from_local(db, source, db_session_minutes_for(db, source), 0, &moved);
            if (status != DB_OK) return status;
        } else if (!db_has_zone(column->type) && source->type == DB_TIME_TZ &&
                   db->settings[DB_SETTING_TIMESTAMPTZ_MODEL]) {
            moved = db_zone_local(source);  /* PostgreSQL's timetz_time: the time as written. */
        } else if (!db_has_zone(column->type) && db_has_zone(source->type)) {
            /* An instant becomes the session's local datetime. */
            status = db_zone_shift(db, source, db_session_minutes_at(db, source), 0, &moved);
            if (status != DB_OK) return status;
            moved = db_zone_local(&moved);
        } else if (column->type == DB_TIME_TZ && source->type == DB_TIMESTAMP_TZ)
            moved = db_zone_reading(db, source);    /* PostgreSQL's: the session's time and offset. */
        if (db_infinite(&moved) && db_zoneless(column->type) == DB_TIME) {
            /* Infinity has no time of day: NULL, as PostgreSQL's cast. */
            db_value_t none;
            db_value_clear(&none);
            return db_copy_cell(db, column, &none, target);
        }
        *target = db_temporal_part(column->type,moved.u.temporal);
        if (db_has_zone(column->type)) target->zone = moved.zone;
        return db_temporal_precision(db,target,column->precision,0);
    }
    if (db_is_interval(column->type) && source->type == column->type) {
        *target = *source;
        return db_interval_assign(db, column->precision, column->scale, target, 0);
    }
    if (column->type == DB_INTERVAL && db_is_any_interval(source->type)) {
        /* PostgreSQL's interval: its fields (a qualifier's) and precision. */
        db_status_t status;
        status = db_pgi_from(db, source, 0, target);
        if (status == DB_OK) db_pgi_qualify(target, column->precision, column->scale);
        return status;
    }
    if (db_is_collection(column->type) || db_is_collection(source->type))
        return db_collection_assign(db, column, source, target);
    if (column->type == DB_RECORD || source->type == DB_RECORD) return db_record_assign(db, column, source, target);
    if (source->type == DB_JSONB && column->type == DB_TEXT) {
        /* A document into a string column: its text. */
        db_value_t text;
        db_status_t status;
        size_t n;
        n = db_jsonb_value_text(source, DB_JSONB_TEXT_SQL, NULL, 0);
        data = (char *)db_alloc(db, n + 1);
        if (!data) return db_alloc_error(db);
        (void)db_jsonb_value_text(source, DB_JSONB_TEXT_SQL, data, n + 1);
        data[n] = '\0';
        db_value_clear(&text);
        text.type = DB_TEXT;
        text.u.basic.text.data = data;
        text.u.basic.text.size = n;
        status = db_copy_cell(db, column, &text, target);
        db_free(db, data);
        return status;
    }
    if (source->type == DB_TEXT && column->type == DB_JSONB) {
        /* A string into a JSONB column: the document it reads as (22P02). */
        db_value_t doc;
        db_status_t status;
        status = db_jsonb_value(db, source->u.basic.text.data, source->u.basic.text.size, 0, &doc);
        if (status != DB_OK) return status;
        status = db_copy_cell(db, column, &doc, target);
        db_free(db, (void *)doc.u.basic.text.data);
        return status;
    }
    if (source->type == DB_BINARY && (db->text_mode & DB_TEXT_MYSQL) && source->u.basic.text.size <= 8 &&
        (column->type == DB_INTEGER || column->type == DB_BIGINT)) {
        /* MySQL's bit values, as its dumps write them (_binary '\1'): the
         * bytes as a big-endian number. */
        db_value_t number;
        unsigned long bits;
        bits = 0;
        for (i = 0; i < source->u.basic.text.size; i++)
            bits = (bits << 8) | (unsigned char)source->u.basic.text.data[i];
        if (bits > (unsigned long)LONG_MAX) return db_fail(db, DB_RANGE, 0, "bit value out of range");
        memset(&number, 0, sizeof(number));
        number.type = DB_INTEGER;
        number.u.basic.integer = (long)bits;
        db_widen(&number, DB_BIGINT);
        return db_copy_cell(db, column, &number, target);
    }
    if (source->type != DB_NULL && source->type != column->type)
        return db_fail(db, DB_TYPE, 0, "assigned value has wrong type");
    if (column->smallint && source->type == DB_INTEGER &&
        (source->u.basic.integer < -32768L || source->u.basic.integer > 32767L))
        return db_fail(db, DB_RANGE, 0, "smallint out of range");
    if (source->type == DB_BINARY) {
        /* Store assignment (9.2): excess X'00' octets are cut, anything
         * else is right truncation; BINARY(n) pads with X'00'. */
        bytes = source->u.basic.text.size;
        padding = 0;
        if (column->char_limit > 0 && bytes > (size_t)column->char_limit) {
            excess = bytes - (size_t)column->char_limit;
            for (i = 0; i < excess; i++)
                if (source->u.basic.text.data[bytes-1-i])
                    return db_fail(db, DB_CONSTRAINT, 0, column->fixed_char ? "BINARY length limit exceeded" :
                                   "VARBINARY length limit exceeded");
            bytes -= excess;
        } else if (column->fixed_char && column->char_limit > 0) padding = (size_t)column->char_limit - bytes;
        if (bytes >= DB_NONE - padding) return db_fail(db, DB_LIMIT, 0, "binary value exceeds host limit");
        data = (char *)db_alloc(db, bytes + padding + 1);
        if (!data) return db_alloc_error(db);
        if (bytes) memcpy(data, source->u.basic.text.data, bytes);
        if (padding) memset(data + bytes, 0, padding);
        data[bytes + padding] = '\0';
        db_value_clear(target);
        target->type = DB_BINARY;
        target->u.basic.text.data = data;
        target->u.basic.text.size = bytes + padding;
        return DB_OK;
    }
    if (source->type == DB_JSONB) {
        /* A document: its bytes, the row's own. */
        bytes = source->u.basic.text.size;
        data = (char *)db_alloc(db, bytes + 1);
        if (!data) return db_alloc_error(db);
        memcpy(data, source->u.basic.text.data, bytes);
        data[bytes] = '\0';
        db_value_clear(target);
        target->type = DB_JSONB;
        target->u.basic.text.data = data;
        target->u.basic.text.size = bytes;
        return DB_OK;
    }
    if (source->type != DB_TEXT) { *target = *source; return DB_OK; }
    if (column->pg_type) {
        /* A PostgreSQL type's value: checked, and in its normal form. */
        db_status_t status;
        char *grown;
        status = db_pg_normal(db, column->pg_type, &source->u.basic.text, 0, normal, &bytes, &grown);
        if (status != DB_OK) return status;
        if (grown) {
            /* A long multirange's normal text: the row's own as it is. */
            db_value_clear(target);
            target->type = DB_TEXT;
            target->u.basic.text.data = grown;
            target->u.basic.text.size = bytes;
            return DB_OK;
        }
        if (bytes != DB_NONE) {
            written = *source;
            written.u.basic.text.data = normal;
            written.u.basic.text.size = bytes;
            source = &written;
        }
    }
    bytes = source->u.basic.text.size;
    padding = 0;
    if (column->char_limit) {
        if (!db_utf8_length(&source->u.basic.text, &length))
            return db_fail(db, DB_TYPE, 0, "invalid UTF-8 for character column");
        if (column->char_limit > 0 && length > (unsigned long)column->char_limit) {
            /* Store assignment (9.2): excess spaces are cut, anything else
             * is right truncation, for CHAR and VARCHAR alike. */
            excess = length - (size_t)column->char_limit;
            for (i = 0; i < excess; i++)
                if (source->u.basic.text.data[bytes-1-i] != ' ')
                    return db_fail(db, DB_CONSTRAINT, 0, column->fixed_char ? "CHAR character limit exceeded" :
                                   "VARCHAR character limit exceeded");
            bytes -= excess;
        } else if (column->fixed_char) {
            padding = (size_t)column->char_limit - length;
        }
    }
    if (bytes >= DB_NONE - padding)
        return db_fail(db, DB_LIMIT, 0, "character value exceeds host limit");
    data = (char *)db_alloc(db, bytes + padding + 1);
    if (!data) return db_alloc_error(db);
    if (bytes) memcpy(data, source->u.basic.text.data, bytes);
    if (padding) memset(data + bytes, ' ', padding);
    data[bytes + padding] = '\0';
    target->type = DB_TEXT;
    target->zone = 0;              /* The column's collation applies, not the value's. */
    target->u.basic.integer = column->fixed_char;
    target->u.basic.text.data = data;
    target->u.basic.text.size = bytes + padding;
    return DB_OK;
}

static db_status_t check_assignment(db_stmt_t *s, size_t dst, db_program_t *program, size_t offset)
{
    db_column_t *column;
    column = (db_column_t *)ds_vec_at(&s->table->columns, dst);
    if (program->type != DB_UNKNOWN && program->type != DB_NULL &&
        !db_can_store_type(program->type,column->type))
        return db_fail(s->db, DB_TYPE, offset, "assignment type differs from column");
    return DB_OK;
}

db_status_t db_check_assignments(db_stmt_t *stmt)
{
    size_t i;
    db_target_t *target;
    db_upsert_set_t *a;
    db_program_t *program;
    db_status_t status;
    if (stmt->upsert) {
        for (a = stmt->upsert; a; a = a->next) {
            status = check_assignment(stmt, a->dst, a->program, a->expr->offset);
            if (status != DB_OK) return status;
        }
    } else {
        for (i = 0; i < ds_vec_size(&stmt->targets); i++) {
            target = (db_target_t *)ds_vec_at(&stmt->targets, i);
            program = *(db_program_t **)ds_vec_at(&stmt->programs, i);
            status = check_assignment(stmt, target->column, program, target->offset);
            if (status != DB_OK) return status;
        }
    }
    return DB_OK;
}

void db_release_change(db_t *db, db_change_t *change, int keep_after)
{
    db_edit_t *edit;
    size_t i;
    if (change->kind == ST_TRUNCATE) db_finish_truncate(db, change, keep_after);
    else if (change->kind == ST_DROP) {
        change->table->plan_refs--;
        if (change->table->detached && !change->table->plan_refs)
            db_table_destroy(db, change->table);
    } else if (db_column_edit(change->kind)) {
        db_finish_columns(db, change, keep_after);
    } else if (change->kind == ST_RENAME_TABLE || change->kind == ST_RENAME_COLUMN) {
        db_free(db, keep_after ? change->old_name : change->new_name);
    } else if (change->kind == ST_ADD_CONSTRAINT || change->kind == ST_DROP_CONSTRAINT) {
        db_finish_constraint(db, change, keep_after);
    } else if (change->kind == ST_UPDATE || change->kind == ST_DELETE) {
        size_t j, width;
        db_value_t *gone, *kept;
        width = ds_vec_size(&change->table->columns);
        for (i = 0; i < ds_vec_size(&change->items); i++) {
            edit = (db_edit_t *)ds_vec_at(&change->items, i);
            gone = keep_after ? edit->before : edit->after;
            kept = keep_after ? edit->after : edit->before;
            if (!gone) continue;
            /* An UPDATE's unchanged strings are shared by both versions
             * (updated_row): the version that stays keeps them. */
            for (j = 0; j < width; j++)
                if (!kept || !db_is_string(gone[j].type) || gone[j].u.basic.text.data != kept[j].u.basic.text.data)
                    db_value_release(db, &gone[j]);
            db_free(db, gone);
        }
    }
    if (change->items.data != NULL) ds_vec_destroy(&change->items);
    db_free(db, change->saved);
    change->saved = NULL;
}

/* Index capacity already covers the original row count. Forward changes
 * keep or reduce that count. Undo runs in reverse statement order and
 * the map retains its capacity on deletion. Neither pass needs a resize.
 * An added key that the other version of the row already had is noted
 * nowhere else: the ordered key view holds it already. */
static ds_status_t change_key(db_t *db, db_table_t *t, const db_value_t *row, const db_value_t *other,
                              size_t pos, int add)
{
    db_key_t key, previous;
    if (row == NULL) return DS_OK;
    db_primary_key(&row[t->primary],&key);
    if (add) {
        ds_status_t rc;
        /* add 2: a key the index held before, put back without allocating. */
        rc = add == 2 ? db_keymap_restore(&t->index, &key, pos) : db_keymap_insert(&t->index, &key, pos);
        if (rc == DS_OK && (!other || !db_primary_key(&other[t->primary], &previous) ||
                            db_key_compare(&key, &previous) != 0))
            db_note_key(db, t, &key);
        return rc;
    }
    return db_keymap_remove(&t->index, &key, NULL);
}

/* Remove the old version of every edited row from the UNIQUE maps, then
 * add the new versions. A duplicate restores the old entries. Undo puts
 * back keys the maps held before, so it needs no new capacity. */
/* An edit's keys: its old row's out, its new row's in. An update (both
 * rows, one slot) moves only the keys whose cells it changes. */
static void edit_remove(db_table_t *t, const db_value_t *row, const db_value_t *other, size_t position)
{
    if (other) db_unique_remove_changed(t, row, other, position);
    else db_unique_remove(t, row, position);
}

static db_status_t edit_insert(db_t *db, db_table_t *t, const db_value_t *row, const db_value_t *other,
                               size_t position)
{
    return other ? db_unique_insert_changed(db, t, row, other, position) : db_unique_insert(db, t, row, position);
}

static db_status_t unique_edits(db_t *db, db_table_t *t, db_edit_t *edits, size_t n, int reverse)
{
    db_value_t *old, *fresh;
    db_status_t status;
    size_t i, j;
    if (!reverse) {
        status = db_unique_reserve(db, t, n);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < n; i++) {
        old = reverse ? edits[i].after : edits[i].before;
        fresh = reverse ? edits[i].before : edits[i].after;
        if (old) edit_remove(t, old, fresh, edits[i].position);
    }
    for (i = 0; i < n; i++) {
        old = reverse ? edits[i].after : edits[i].before;
        fresh = reverse ? edits[i].before : edits[i].after;
        if (!fresh) continue;
        status = edit_insert(db, t, fresh, old, edits[i].position);
        if (status == DB_OK) continue;
        for (j = 0; j < i; j++) {
            old = reverse ? edits[j].after : edits[j].before;
            fresh = reverse ? edits[j].before : edits[j].after;
            if (fresh) edit_remove(t, fresh, old, edits[j].position);
        }
        for (j = 0; j < n; j++) {
            old = reverse ? edits[j].after : edits[j].before;
            fresh = reverse ? edits[j].before : edits[j].after;
            if (old) (void)edit_insert(db, t, old, fresh, edits[j].position);
        }
        return status;
    }
    return DB_OK;
}

/* An UPDATE that leaves a row's primary key as it was needs no index work:
 * the key keeps its slot. Any other edit takes its old key out first. */
static int same_key(const db_table_t *t, const db_edit_t *edit)
{
    db_key_t a, b;
    const db_value_t *x, *y;
    if (!edit->before || !edit->after) return 0;
    x = &edit->before[t->primary];
    y = &edit->after[t->primary];
    if (x->type == DB_INTEGER && y->type == DB_INTEGER) return x->u.basic.integer == y->u.basic.integer;
    return db_primary_key(x, &a) && db_primary_key(y, &b) && db_key_compare(&a, &b) == 0;
}

db_status_t db_apply_edits(db_t *db, db_change_t *change, int reverse)
{
    db_table_t *t;
    db_edit_t *edits;
    size_t i, n, j;
    ds_status_t rc;
    db_status_t status;
    t = change->table;
    t->write_serial++;
    edits = (db_edit_t *)ds_vec_data(&change->items);
    n = ds_vec_size(&change->items);
    if (db_rows_keyed(t)) {
        status = unique_edits(db, t, edits, n, reverse);
        if (status != DB_OK) return status;
    }
    if (t->primary != DB_NONE && !change->keys_kept) {
        for (i = 0; i < n; i++)
            if (!same_key(t, &edits[i]))
                change_key(db, t, reverse ? edits[i].after : edits[i].before, NULL, edits[i].position, 0);
        for (i = 0; i < n; i++) {
            if (same_key(t, &edits[i])) continue;
            rc = change_key(db, t, reverse ? edits[i].before : edits[i].after,
                            reverse ? edits[i].after : edits[i].before, edits[i].position, reverse ? 2 : 1);
            if (rc != DS_OK) {
                for (j = 0; j < i; j++)
                    if (!same_key(t, &edits[j]))
                        change_key(db, t, reverse ? edits[j].before : edits[j].after, NULL, edits[j].position, 0);
                for (j = 0; j < n; j++)
                    if (!same_key(t, &edits[j]))
                        change_key(db, t, reverse ? edits[j].after : edits[j].before, NULL, edits[j].position, 2);
                if (db_rows_keyed(t))
                    (void)unique_edits(db, t, edits, n, !reverse);
                if (rc == DS_EXISTS) {
                    const db_value_t *at;
                    at = reverse ? edits[i].before : edits[i].after;
                    return db_primary_violation(db, t, at ? &at[t->primary] : NULL);
                }
                return db_alloc_error(db);
            }
        }
    }
    for (i = 0; i < n; i++)
        db_slot(t, edits[i].position)->stored = reverse ? edits[i].before : edits[i].after;
    if (change->kind == ST_DELETE) {
        if (reverse) t->holes -= n;
        else t->holes += n;
    }
    return DB_OK;
}

int db_is_generated(const db_table_t *t, size_t column)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->generated); i++)
        if (((const db_generated_t *)ds_vec_at((ds_vec_t *)&t->generated, i))->column == column) return 1;
    return 0;
}

int db_generated_mentions(db_stmt_t *s, const db_table_t *t, const char *column)
{
    const db_generated_t *g;
    size_t i;
    int found;
    found = 0;
    for (i = 0; i < ds_vec_size(&t->generated); i++) {
        g = (const db_generated_t *)ds_vec_at((ds_vec_t *)&t->generated, i);
        if (!db_text_mentions(s, g->text, column)) continue;
        if (!db_hidden_column((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, g->column))) return 1;
        found = 2;
    }
    return found;
}

/* The generated columns of an owned row from its other columns, but for
 * those in kept (NULL: none), whose cells stay. */
static db_status_t generate(db_stmt_t *s, db_value_t *row, const unsigned char *kept)
{
    db_generated_program_t *g;
    db_value_t value, cell;
    size_t i;
    db_status_t status;
    db_value_clear(&value);
    db_value_clear(&cell);
    for (i = 0; i < ds_vec_size(&s->generated); i++) {
        g = (db_generated_program_t *)ds_vec_at(&s->generated, i);
        if (kept && (kept[g->column / 8] & (1 << (g->column % 8)))) continue;
        /* A row start reads the transaction's time, read once. */
        if (!s->db->version_time_set &&
            ((db_instruction_t *)ds_vec_at(&g->program->code, 0))->op == OP_ROW_START) {
            status = db_version_time(s->db);
            if (status != DB_OK) return status;
        }
        status = db_eval(s, g->program, row, &value);
        if (status == DB_OK)
            status = db_copy_cell(s->db, (db_column_t *)ds_vec_at(&s->table->columns, g->column), &value, &cell);
        if (status != DB_OK) return status;
        db_value_release(s->db, &row[g->column]);
        row[g->column] = cell;
    }
    return DB_OK;
}

db_status_t db_generate(db_stmt_t *s, db_value_t *row) { return generate(s, row, NULL); }

/* The generated columns an update assigning `assigned` leaves as they are,
 * as PostgreSQL leaves them: set in kept are those whose programs read the
 * row's cells alone, none of them assigned, and that are not assigned
 * themselves. None with triggers, which may change any cell, nor when no
 * column is marked (any may change). */
static void generated_kept(db_stmt_t *s, const unsigned char *assigned, unsigned char *kept)
{
    const db_generated_program_t *g;
    size_t i, j;
    int any;
    memset(kept, 0, DB_MAX_COLUMNS / 8);
    for (any = 0, j = 0; j < DB_MAX_COLUMNS / 8; j++) any |= assigned[j];
    if (!any || s->triggers) return;
    for (i = 0; i < ds_vec_size(&s->generated); i++) {
        g = (const db_generated_program_t *)ds_vec_at(&s->generated, i);
        if (!g->pure || (assigned[g->column / 8] & (1 << (g->column % 8)))) continue;
        for (j = 0; j < DB_MAX_COLUMNS / 8 && !(g->inputs[j] & assigned[j]); j++) continue;
        if (j == DB_MAX_COLUMNS / 8) kept[g->column / 8] |= (unsigned char)(1 << (g->column % 8));
    }
}

/* The one generated column `column` of an owned row, as db_generate
 * computes it; the row's other cells stay as they are. */
db_status_t db_generate_column(db_stmt_t *s, db_value_t *row, size_t column)
{
    db_generated_program_t *g;
    db_value_t value, cell;
    size_t i;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&s->generated); i++) {
        g = (db_generated_program_t *)ds_vec_at(&s->generated, i);
        if (g->column != column) continue;
        db_value_clear(&value);
        db_value_clear(&cell);
        status = db_eval(s, g->program, row, &value);
        if (status == DB_OK)
            status = db_copy_cell(s->db, (db_column_t *)ds_vec_at(&s->table->columns, column), &value, &cell);
        if (status != DB_OK) return status;
        db_value_release(s->db, &row[column]);
        row[column] = cell;
        return DB_OK;
    }
    return db_fail(s->db, DB_ERROR, 0, "the generated column has no program");
}

/* NULL (unknown) satisfies a CHECK constraint, as in SQL:2023. */
db_status_t db_check_row(db_stmt_t *s, const db_value_t *row)
{
    db_check_program_t *check;
    db_value_t result;
    db_status_t status;
    char message[192];
    size_t i;
    for (i = 0; i < ds_vec_size(&s->domain_checks); i++) {
        const db_domain_rules_t *d;
        d = (const db_domain_rules_t *)ds_vec_at(&s->domain_checks, i);
        status = db_domain_check(d->rules, &row[d->column]);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&s->checks); i++) {
        check = (db_check_program_t *)ds_vec_at(&s->checks, i);
        status = db_eval(s, check->program, row, &result);
        if (status != DB_OK) return status;
        if (check->view_option && (result.type == DB_NULL || !result.u.basic.integer)) {
            if (check->view_option == 4) {
                sprintf(message, "no partition of relation %.48s found for row", check->name);
                return db_fail_state(s->db, "23514", DB_CONSTRAINT, 0, message);
            }
            if (check->view_option == 3) {
                sprintf(message, "new row violates row-level security policy for table %.48s", check->name);
                return db_fail_state(s->db, "42501", DB_DENIED, 0, message);
            }
            if (check->view_option == 2) sprintf(message, "period %.63s must start before it ends", check->name);
            else if (db_partitions_present(s->db) && db_is_partition(s->db, check->name)) {
                /* A partition's view: its bound, as PostgreSQL words it. */
                sprintf(message, "new row for relation %.48s violates partition constraint",
                        db_bare_name(check->name));
                return db_fail_state(s->db, "23514", DB_CONSTRAINT, 0, message);
            } else sprintf(message, "new row violates WITH CHECK OPTION of view %.48s", check->name);
            return db_fail(s->db, DB_CONSTRAINT, 0, message);
        }
        if (result.type != DB_NULL && !result.u.basic.integer) {
            /* PostgreSQL's words, and the row in its detail. */
            char detail[192];
            sprintf(message, "new row for relation \"%.63s\" violates check constraint \"%.63s\"",
                    db_bare_name(s->table->name), check->name);
            db_row_detail(s->db, s->table, row, detail, sizeof(detail));
            return db_violation(s->db, "23514", message, check->name, s->table, NULL, detail);
        }
    }
    return DB_OK;
}

static db_status_t own_value(db_t *db, const db_value_t *in, db_value_t *out)
{
    char *data;
    size_t size;
    *out = *in;
    if (!db_is_string(in->type)) return DB_OK;
    size = in->u.basic.text.size;
    data = (char *)db_alloc(db, size + 1);
    if (!data) { db_value_clear(out); return db_alloc_error(db); }
    if (size) memcpy(data, in->u.basic.text.data, size);
    data[size] = '\0';
    out->u.basic.text.data = data;
    return DB_OK;
}

/* Evaluate the RETURNING list over one written row and keep owned cells.
 * The caller sets left_id to the row's identifier for ROW_ID. */
db_status_t db_return_row(db_stmt_t *s, const db_value_t *row)
{
    db_projection_t *projection;
    db_value_t *out, value;
    db_status_t status;
    size_t i, width;
    width = ds_vec_size(&s->projections);
    if (s->delta == DELTA_FINAL && ds_vec_push(&s->final_ids, &s->left_id) != DS_OK) return db_alloc_error(s->db);
    out = (db_value_t *)db_calloc(s->db, width, sizeof(*out));
    if (!out) return db_alloc_error(s->db);
    if (ds_vec_push(&s->returned, &out) != DS_OK) {
        db_free(s->db, out);
        return db_alloc_error(s->db);
    }
    for (i = 0; i < width; i++) {
        projection = (db_projection_t *)ds_vec_at(&s->projections, i);
        status = db_eval(s, projection->program, row, &value);
        if (status == DB_OK) status = own_value(s->db, &value, &out[i]);
        if (status != DB_OK) return status;
    }
    db_rewind_text(s);
    return DB_OK;
}

void db_clear_returned(db_stmt_t *s)
{
    size_t i, width;
    /* Most statements return no rows this way: nothing to give back. */
    if (!s->returned.data && !DB_VSIZE(&s->final_ids)) {
        s->returned_position = 0;
        return;
    }
    width = ds_vec_size(&s->projections);
    for (i = 0; i < ds_vec_size(&s->returned); i++)
        db_row_destroy(s->db, *(db_value_t **)ds_vec_at(&s->returned, i), width);
    ds_vec_destroy(&s->returned);
    ds_vec_init(&s->returned, sizeof(db_value_t *), &s->db->context);
    ds_vec_clear(&s->final_ids);
    s->returned_position = 0;
}

/* Keep a batch of the statement's result (a query with a delta table). */
db_status_t db_buffer_batch(db_stmt_t *s, const db_batch_t *batch)
{
    db_value_t *out, value;
    db_status_t status;
    size_t i, j;
    for (i = 0; i < batch->row_count; i++) {
        out = (db_value_t *)db_calloc(s->db, batch->column_count, sizeof(*out));
        if (!out) return db_alloc_error(s->db);
        if (ds_vec_push(&s->returned, &out) != DS_OK) {
            db_free(s->db, out);
            return db_alloc_error(s->db);
        }
        for (j = 0; j < batch->column_count; j++) {
            status = db_vector_cell(s->db, &batch->columns[j], i, &value);
            if (status == DB_OK) status = own_value(s->db, &value, &out[j]);
            if (status != DB_OK) return status;
        }
    }
    return DB_OK;
}

/* FINAL TABLE: the rows the change returned must still be as it left them
 * after its AFTER triggers and referential actions. */
db_status_t db_check_final(db_stmt_t *s, size_t offset)
{
    db_projection_t *projection;
    db_value_t id, value, *row;
    db_row_slot_t *slot;
    db_status_t status;
    size_t i, j, position;
    for (i = 0; i < ds_vec_size(&s->returned); i++) {
        row = *(db_value_t **)ds_vec_at(&s->returned, i);
        id = db_row_id_value(*(unsigned long *)ds_vec_at(&s->final_ids, i));
        position = db_exact_row_slot(s->table, &id);
        slot = position == DB_NONE ? NULL : db_slot(s->table, position);
        for (j = 0; slot && j < ds_vec_size(&s->projections); j++) {
            projection = (db_projection_t *)ds_vec_at(&s->projections, j);
            status = db_eval(s, projection->program, db_row_get(s->db, s->table, slot), &value);
            if (status != DB_OK) return status;
            if (db_compare_values(&value, &row[j])) slot = NULL;
        }
        if (!slot) return db_fail(s->db, DB_STATE, offset, "a trigger or referential action changed a row of FINAL TABLE");
    }
    return DB_OK;
}

/* A cell the UPDATE leaves alone already fits its column: copy it as is.
 * Without triggers, which may replace cells of the new version, its
 * string is shared with the old version (db_release_change). */
static db_status_t clone_cell(db_t *db, const db_value_t *source, db_value_t *target, int share)
{
    char *data;
    size_t n;
    *target = *source;
    if (!db_is_string(source->type) || share) return DB_OK;
    n = source->u.basic.text.size;
    data = (char *)db_alloc(db, n + 1);
    if (!data) {
        db_value_clear(target);
        return db_alloc_error(db);
    }
    if (n) memcpy(data, source->u.basic.text.data, n);
    data[n] = '\0';
    target->u.basic.text.data = data;
    return DB_OK;
}

static void release_image(db_t *db, const db_value_t *before, db_value_t *after, size_t width);

db_status_t db_updated_row(db_stmt_t *stmt, db_edit_t *edit, const unsigned char *assigned)
{
    db_value_t values[DB_MAX_COLUMNS];
    db_table_t *t;
    const db_target_t *targets;
    db_program_t **programs;
    db_column_t *columns;
    db_status_t status;
    size_t i, width, count;
    int generated, share, nulled;
    unsigned char kept[DB_MAX_COLUMNS / 8];
    t = stmt->table;
    nulled = 0;
    width = DB_VSIZE(&t->columns);
    columns = (db_column_t *)DB_VDATA(&t->columns);
    generated = DB_VSIZE(&t->generated) != 0;
    targets = (const db_target_t *)DB_VDATA(&stmt->targets);
    programs = (db_program_t **)DB_VDATA(&stmt->programs);
    count = DB_VSIZE(&stmt->targets);
    memcpy(values, edit->before, width * sizeof(values[0]));
    for (i = 0; i < count; i++) {
        /* SET generated = DEFAULT: computed below. */
        if (generated && db_is_generated(t, targets[i].column)) continue;
        status = db_eval(stmt, programs[i], edit->before, &values[targets[i].column]);
        if (status == DB_OK)
            status = db_default_marked(stmt, &columns[targets[i].column], &values[targets[i].column]);
        if (status != DB_OK) return status;
    }
    /* FOR PORTION OF: the row keeps the part of its period inside the bounds. */
    if (stmt->portion_name) {
        if (db_compare_values(&values[t->period_start], &stmt->portion_values[0]) < 0)
            values[t->period_start] = stmt->portion_values[0];
        if (db_compare_values(&stmt->portion_values[1], &values[t->period_end]) < 0)
            values[t->period_end] = stmt->portion_values[1];
    }
    edit->after = (db_value_t *)db_alloc(stmt->db, width * sizeof(*edit->after));
    if (edit->after == NULL) return db_alloc_error(stmt->db);
    share = !stmt->triggers;
    /* A generated column whose inputs the update leaves keeps its cell. */
    if (generated) generated_kept(stmt, assigned, kept);
    for (i = 0; i < width; i++) {
        if (!(assigned[i / 8] & (1 << (i % 8))) &&
            (!generated || (kept[i / 8] & (1 << (i % 8))) || !db_is_generated(t, i))) {
            if (share || !db_is_string(values[i].type)) {
                edit->after[i] = values[i];
                continue;
            }
            status = clone_cell(stmt->db, &values[i], &edit->after[i], 0);
        } else if (values[i].type == DB_NULL && columns[i].not_null) {
            /* Checked once the row is whole, after its BEFORE triggers. */
            db_value_clear(&edit->after[i]);
            nulled = 1;
            continue;
        } else status = db_copy_cell(stmt->db, &columns[i], &values[i], &edit->after[i]);
        if (status != DB_OK) {
            /* The row is released with its cells: the rest are empty. */
            for (; i < width; i++) db_value_clear(&edit->after[i]);
            return status;
        }
    }
    if (stmt->triggers) {
        status = db_trigger_before_row_skip(stmt, DB_EVENT_UPDATE, assigned, edit->before, edit->after);
        if (status == DB_DONE) {
            /* A trigger left the row as it is. */
            release_image(stmt->db, edit->before, edit->after, width);
            edit->after = NULL;
            return DB_DONE;
        }
        if (status != DB_OK) return status;
    }
    if (ds_vec_size(&stmt->generated)) {
        status = generate(stmt, edit->after, generated ? kept : NULL);
        if (status != DB_OK) return status;
    }
    if (nulled || stmt->triggers) {
        status = db_not_null_row(stmt, t, edit->after);
        if (status != DB_OK) return status;
    }
    return DB_HAS_CHECKS(stmt) ? db_check_row(stmt, edit->after) : DB_OK;
}

/* FOR PORTION OF: the bounds as values of the period's columns, FROM
 * before TO. */
static db_status_t portion_bounds(db_stmt_t *s)
{
    const db_column_t *col;
    db_value_t value;
    db_status_t status;
    size_t i;
    col = (const db_column_t *)ds_vec_at(&s->table->columns, s->table->period_start);
    for (i = 0; i < 2; i++) {
        status = db_eval(s, s->portion_programs[i], NULL, &value);
        if (status != DB_OK) return status;
        if (value.type == DB_NULL) break;
        status = db_copy_cell(s->db, col, &value, &s->portion_values[i]);
        if (status != DB_OK) return status;
    }
    if (i < 2 || db_compare_values(&s->portion_values[0], &s->portion_values[1]) >= 0)
        return db_fail(s->db, DB_RANGE, s->portion_offset, "invalid FOR PORTION OF bounds: FROM must precede TO");
    return DB_OK;
}

/* An UPDATE no one reads the old rows of (unjournaled, no triggers, no
 * RETURNING or delta table, no checks, generated columns, unique keys,
 * indexes or periods, keys kept) writes its rows in place: first every
 * new value, so that SET and WHERE read the rows as they were and an
 * error changes nothing, then the writes. */
static int update_in_place(const db_stmt_t *stmt, const db_change_t *change)
{
    const db_table_t *t;
    t = stmt->table;
    return stmt->kind == ST_UPDATE && change->unjournaled && change->keys_kept && !stmt->triggers &&
           !stmt->returning && !stmt->portion_name && stmt->delta == DELTA_NONE && !DB_HAS_CHECKS(stmt) &&
           !ds_vec_size(&stmt->generated) && !ds_vec_size(&t->generated) && !ds_vec_size(&t->uniques) &&
           !ds_vec_size(&t->indexes) && !t->build && !t->disk && ds_vec_size(&stmt->targets) <= DB_MAX_COLUMNS;
}

static db_status_t room_for_updates(db_stmt_t *stmt, size_t rows, size_t count)
{
    db_value_t *cells;
    size_t *slots, room;
    if (rows <= stmt->update_room) return DB_OK;
    room = stmt->update_room ? stmt->update_room * 2 : 64;
    if (room < rows) room = rows;
    if (room > DB_NONE / sizeof(db_value_t) / (count ? count : 1)) return db_fail(stmt->db, DB_LIMIT, 0, "too many updated rows");
    cells = (db_value_t *)db_alloc(stmt->db, room * (count ? count : 1) * sizeof(*cells));
    slots = (size_t *)db_alloc(stmt->db, room * sizeof(*slots));
    if (!cells || !slots) {
        db_free(stmt->db, cells);
        db_free(stmt->db, slots);
        return db_alloc_error(stmt->db);
    }
    if (stmt->update_room) {
        memcpy(cells, stmt->update_cells, stmt->update_room * count * sizeof(*cells));
        memcpy(slots, stmt->update_slots, stmt->update_room * sizeof(*slots));
    }
    db_free(stmt->db, stmt->update_cells);
    db_free(stmt->db, stmt->update_slots);
    stmt->update_cells = cells;
    stmt->update_slots = slots;
    stmt->update_room = room;
    return DB_OK;
}

static db_status_t mutate_in_place(db_stmt_t *stmt, size_t pos, size_t end)
{
    db_table_t *t;
    const db_target_t *targets;
    db_program_t **programs;
    db_column_t *columns;
    db_value_t value, *row, *cells;
    db_status_t status;
    size_t count, n, i, k, slot;
    t = stmt->table;
    columns = (db_column_t *)DB_VDATA(&t->columns);
    targets = (const db_target_t *)DB_VDATA(&stmt->targets);
    programs = (db_program_t **)DB_VDATA(&stmt->programs);
    count = DB_VSIZE(&stmt->targets);
    n = 0;
    status = DB_OK;
    for (; pos < end; pos++) {
        if (DB_INTERRUPTED(stmt->db)) { status = DB_CANCELLED; break; }
        slot = (stmt->probe_list || stmt->range_active) && !stmt->scan_fallback ? stmt->probe_slots[pos] : pos;
        if (!db_slot(t, slot)->stored) continue;
        stmt->left_id = db_slot(t, slot)->id;
        if (stmt->predicate != NULL && !(stmt->range_active && stmt->range_decides)) {
            /* An evicted row is tested as a copy; one that matches comes back. */
            status = db_test(stmt, stmt->predicate, db_row_peek(stmt->db, t, db_slot(t, slot), &stmt->held));
            if (status == DB_DONE) { status = DB_OK; continue; }
            if (status != DB_ROW) break;
            status = DB_OK;
        }
        status = db_row_load(stmt->db, t, db_slot(t, slot), &row);
        if (status != DB_OK) break;
        status = room_for_updates(stmt, n + 1, count);
        if (status != DB_OK) break;
        cells = stmt->update_cells + n * count;
        for (i = 0; i < count; i++) {
            status = db_eval(stmt, programs[i], row, &value);
            if (status == DB_OK) status = db_default_marked(stmt, &columns[targets[i].column], &value);
            if (status == DB_OK) status = db_copy_cell(stmt->db, &columns[targets[i].column], &value, &cells[i]);
            if (status != DB_OK) {
                for (k = 0; k < i; k++) db_value_release(stmt->db, &cells[k]);
                break;
            }
        }
        if (status != DB_OK) break;
        stmt->update_slots[n++] = slot;
    }
    if (status != DB_OK) {
        for (k = 0; k < n * count; k++) db_value_release(stmt->db, &stmt->update_cells[k]);
        return status;
    }
    /* Every value is ready: write them. */
    for (k = 0; k < n; k++) {
        row = db_slot(t, stmt->update_slots[k])->stored;
        cells = stmt->update_cells + k * count;
        for (i = 0; i < count; i++) {
            db_value_release(stmt->db, &row[targets[i].column]);
            row[targets[i].column] = cells[i];
        }
    }
    stmt->changes = n;
    return DB_OK;
}

db_status_t db_mutate(db_stmt_t *stmt, db_change_t *change)
{
    db_edit_t edit;
    db_status_t status;
    size_t pos, end;
    pos = 0; end = ds_vec_size(&stmt->table->rows);
    /* A DOUBLE key several integer keys round to: every row, the WHERE
     * deciding (scan_fallback). */
    if (stmt->scan_fallback) {}
    else if (stmt->probe_list || stmt->range_active) end = stmt->probe_count;
    else if (stmt->lookup != NULL) {
        pos = stmt->point_row;
        if (pos != DB_NONE) end = pos + 1;
    } else if (stmt->lower_id || stmt->upper_id) {
        pos = stmt->scan_first;
        end = stmt->scan_end;
    }
    ds_vec_init(&change->items, sizeof(edit), &stmt->db->context);
    /* A key range bounds the edits; reserving it keeps the pushes cheap. */
    if (end > pos && end - pos <= 4096 && !stmt->scan_fallback && (stmt->lookup || stmt->lower_id ||
                                            stmt->upper_id || stmt->probe_list || stmt->range_active))
        (void)ds_vec_reserve(&change->items, end - pos);
    status = stmt->portion_name ? portion_bounds(stmt) : DB_OK;
    if (stmt->kind == ST_UPDATE) {
        size_t i, c;
        for (i = 0; i < ds_vec_size(&stmt->targets); i++) {
            c = ((db_target_t *)ds_vec_at(&stmt->targets, i))->column;
            change->assigned[c / 8] |= (unsigned char)(1 << (c % 8));
        }
        /* FOR PORTION OF may narrow the period. */
        for (i = 0; stmt->portion_name && i < 2; i++) {
            c = i ? stmt->table->period_end : stmt->table->period_start;
            change->assigned[c / 8] |= (unsigned char)(1 << (c % 8));
        }
        /* Keys stay unless SET, a trigger or a generated column can move them. */
        c = stmt->table->primary;
        change->keys_kept = c != DB_NONE && ds_vec_size(&stmt->targets) && !stmt->triggers &&
                            !ds_vec_size(&stmt->table->generated) &&
                            !(change->assigned[c / 8] & (1 << (c % 8)));
        if (status == DB_OK && update_in_place(stmt, change)) {
            /* No edits: the rows change where they are. */
            ds_vec_destroy(&change->items);
            return mutate_in_place(stmt, pos, end);
        }
    }
    for (; status == DB_OK && pos < end; pos++) {
        if (DB_INTERRUPTED(stmt->db)) { status = DB_CANCELLED; break; }
        edit.position = (stmt->probe_list || stmt->range_active) && !stmt->scan_fallback ?
                        stmt->probe_slots[pos] : pos;
        edit.after = NULL;
        if (db_slot(stmt->table, edit.position)->stored == NULL) continue;
        stmt->left_id = db_slot(stmt->table, edit.position)->id;
        /* Slots of a key range the WHERE is exactly satisfy it. An evicted
         * row is tested as a copy; one that matches comes back (evict.c). */
        if (stmt->predicate != NULL && !(stmt->range_active && stmt->range_decides)) {
            status = db_test(stmt, stmt->predicate,
                             db_row_peek(stmt->db, stmt->table, db_slot(stmt->table, edit.position), &stmt->held));
            if (status == DB_DONE) { status = DB_OK; continue; }
            if (status != DB_ROW) break;
            status = DB_OK;
        }
        status = db_row_load(stmt->db, stmt->table, db_slot(stmt->table, edit.position), &edit.before);
        if (status != DB_OK) break;
        /* FOR PORTION OF changes the rows whose period overlaps the bounds. */
        if (stmt->portion_name &&
            (db_compare_values(&edit.before[stmt->table->period_start], &stmt->portion_values[1]) >= 0 ||
             db_compare_values(&stmt->portion_values[0], &edit.before[stmt->table->period_end]) >= 0)) continue;
        if (stmt->kind == ST_DELETE && stmt->triggers) {
            status = db_trigger_before_row_skip(stmt, DB_EVENT_DELETE, NULL, edit.before, NULL);
            if (status == DB_DONE) { status = DB_OK; continue; }
            if (status != DB_OK) break;
        }
        {
            db_edit_t *kept;
            kept = (db_edit_t *)ds_vec_emplace(&change->items);
            if (!kept) { status = db_alloc_error(stmt->db); break; }
            *kept = edit;
            if (stmt->kind == ST_UPDATE) {
                status = db_updated_row(stmt, kept, change->assigned);
                if (status == DB_DONE) {
                    ds_vec_pop(&change->items, NULL);
                    status = DB_OK;
                    continue;
                }
                if (status != DB_OK) break;
            }
        }
    }
    /* RETURNING reads the rows before the edits are published. */
    for (pos = 0; status == DB_OK && stmt->returning && pos < ds_vec_size(&change->items); pos++) {
        db_edit_t *e;
        if (DB_INTERRUPTED(stmt->db)) { status = DB_CANCELLED; break; }
        e = (db_edit_t *)ds_vec_at(&change->items, pos);
        stmt->left_id = db_slot(stmt->table, e->position)->id;
        status = db_return_row(stmt, stmt->kind == ST_DELETE || stmt->delta == DELTA_OLD ? e->before : e->after);
    }
    if (status == DB_OK) status = db_apply_edits(stmt->db, change, 0);
    if (status != DB_OK) db_release_change(stmt->db, change, 0);
    else stmt->changes = ds_vec_size(&change->items);
    return status;
}

/* An upsert's new image without the strings it shares with the old
 * version of its row. */
static void release_image(db_t *db, const db_value_t *before, db_value_t *after, size_t width)
{
    size_t i;
    if (!after) return;
    for (i = 0; i < width; i++)
        if (!db_is_string(after[i].type) || after[i].u.basic.text.data != before[i].u.basic.text.data)
            db_value_release(db, &after[i]);
    db_free(db, after);
}

/* The same excluded row, assignments, coercions and constraints for
 * resident and paged conflicts. The caller owns a new image only on
 * DB_OK. DB_DONE means the conflict predicate declined this row. With
 * share (no triggers), the image's unassigned cells are the old row's,
 * strings too, as an UPDATE's are (db_updated_row); the caller releases
 * it with release_image. */
db_status_t db_upsert_image(db_stmt_t *s, db_change_t *change, db_edit_t *edit, const db_value_t *incoming,
                            int share)
{
    db_upsert_set_t *assignment;
    db_value_t input[2 * DB_MAX_COLUMNS], values[DB_MAX_COLUMNS], predicate;
    db_column_t *cols;
    db_status_t status;
    size_t i, width;
    int nulled;
    unsigned char set[(DB_MAX_COLUMNS + 7) / 8], kept[DB_MAX_COLUMNS / 8];
    width = ds_vec_size(&s->table->columns);
    cols = (db_column_t *)ds_vec_data(&s->table->columns);
    edit->after = NULL;
    nulled = 0;
    memcpy(input, edit->before, width * sizeof(*input));
    memcpy(input + width, incoming, width * sizeof(*input));
    if (s->upsert_predicate) {
        status = db_eval(s, s->upsert_predicate, input, &predicate);
        if (status != DB_OK) return status;
        if (predicate.type == DB_NULL || !predicate.u.basic.integer) return DB_DONE;
    }
    memcpy(values, edit->before, width * sizeof(*values));
    memset(set, 0, sizeof(set));
    for (assignment = s->upsert; assignment; assignment = assignment->next) {
        status = db_eval(s, assignment->program, input, &values[assignment->dst]);
        if (status == DB_OK)
            status = db_default_marked(s, (db_column_t *)ds_vec_at(&s->table->columns, assignment->dst),
                                       &values[assignment->dst]);
        if (status != DB_OK) return status;
        change->assigned[assignment->dst / 8] |= (unsigned char)(1 << (assignment->dst % 8));
        set[assignment->dst / 8] |= (unsigned char)(1 << (assignment->dst % 8));
    }
    edit->after = (db_value_t *)db_calloc(s->db, width, sizeof(*edit->after));
    if (!edit->after) return db_alloc_error(s->db);
    share = share && !s->triggers;
    /* The generated columns are computed below, never shared, but for
     * those whose inputs the assignments leave (generated_kept). */
    generated_kept(s, set, kept);
    for (i = 0; i < DB_VSIZE(&s->table->generated); i++) {
        size_t c;
        c = ((const db_generated_t *)DB_VDATA(&s->table->generated))[i].column;
        if (!(kept[c / 8] & (1 << (c % 8)))) set[c / 8] |= (unsigned char)(1 << (c % 8));
    }
    for (i = 0; i < width; i++) {
        if (share && !(set[i / 8] & (1 << (i % 8)))) {
            edit->after[i] = values[i];
            continue;
        }
        if (values[i].type == DB_NULL && cols[i].not_null) { nulled = 1; continue; }
        status = db_copy_cell(s->db, &cols[i], &values[i], &edit->after[i]);
        if (status != DB_OK) goto failed;
    }
    if (s->triggers) {
        /* DB_DONE: a trigger left the row as it is, as a declined conflict. */
        status = db_trigger_before_row_skip(s, DB_EVENT_UPDATE, change->assigned, edit->before, edit->after);
        if (status != DB_OK) goto failed;
    }
    if (ds_vec_size(&s->generated)) {
        status = generate(s, edit->after, kept);
        if (status != DB_OK) goto failed;
    }
    if (nulled || s->triggers) {
        status = db_not_null_row(s, s->table, edit->after);
        if (status != DB_OK) goto failed;
    }
    if (DB_HAS_CHECKS(s)) {
        status = db_check_row(s, edit->after);
        if (status != DB_OK) goto failed;
    }
    return DB_OK;
failed:
    release_image(s->db, edit->before, edit->after, width);
    edit->after = NULL;
    return status;
}

/* Whether program reads cell `cell` of its input row. */
static int program_reads(const db_program_t *program, size_t cell)
{
    const db_instruction_t *ins;
    size_t i;
    for (i = 0; i < ds_vec_size(&program->code); i++) {
        ins = (const db_instruction_t *)ds_vec_at((ds_vec_t *)&program->code, i);
        if (ins->op == OP_COLUMN && ins->index == cell) return 1;
    }
    return 0;
}

/* Whether a generated column's program cannot fail, so that a proposed
 * row that conflicts would raise no error computing it, as PostgreSQL's
 * does: names, literals, hashes, case, lengths, strings joined, tests. */
static int never_fails(const db_program_t *program)
{
    const db_instruction_t *ins;
    size_t i;
    for (i = 0; i < ds_vec_size(&program->code); i++) {
        ins = (const db_instruction_t *)ds_vec_at((ds_vec_t *)&program->code, i);
        switch (ins->op) {
        case OP_COLUMN: case OP_LITERAL: case OP_CRC32: case OP_MD5: case OP_SHA1: case OP_SHA256: case OP_LOWER:
        case OP_UPPER: case OP_CHARS: case OP_OCTETS: case OP_CONCAT: case OP_COALESCE: case OP_IS_NULL:
        case OP_IS_NOT_NULL: case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_AND:
        case OP_OR: case OP_NOT:
            break;
        case OP_PIPE:
            /* || of strings; of arrays it may pass a cardinality. */
            if (ins->result_type != DB_TEXT && ins->result_type != DB_BINARY) return 0;
            break;
        default:
            return 0;
        }
    }
    return 1;
}

int db_upsert_defers(db_stmt_t *s)
{
    const db_generated_t *g;
    const db_upsert_set_t *a;
    const db_unique_t *u;
    size_t i, j, width;
    if (!s->upsert || !ds_vec_size(&s->generated) || s->triggers || DB_HAS_CHECKS(s) || s->db->writer) return 0;
    for (i = 0; i < ds_vec_size(&s->generated); i++)
        if (!never_fails(((const db_generated_program_t *)ds_vec_at(&s->generated, i))->program)) return 0;
    width = ds_vec_size(&s->table->columns);
    u = s->conflict_unique ? *(db_unique_t **)ds_vec_at(&s->table->uniques, s->conflict_unique - 1) : NULL;
    for (i = 0; i < ds_vec_size(&s->table->generated); i++) {
        g = (const db_generated_t *)ds_vec_at(&s->table->generated, i);
        if (((const db_column_t *)ds_vec_at(&s->table->columns, g->column))->not_null) return 0;
        for (j = 0; u && j < u->count; j++)
            if (u->columns[j] == g->column) return 0;
        for (a = s->upsert; a; a = a->next)
            if (program_reads(a->program, width + g->column)) return 0;
        if (s->upsert_predicate && program_reads(s->upsert_predicate, width + g->column)) return 0;
    }
    return 1;
}

/* Each input row gets a normal INSERT or UPDATE journal record. This
 * preserves input order for repeated keys, recovery and reverse undo.
 * With generate, the row's generated columns are computed if it goes in
 * (db_upsert_defers). */
static db_status_t upsert_one(db_stmt_t *s, db_value_t **incoming, db_change_t *change, int generate)
{
    db_table_t *t;
    db_edit_t edit;
    size_t *hit, pos, width;
    db_key_t key;
    db_status_t status;
    t = s->table;
    change->table = t;
    change->name = t->name;
    change->count = 1;
    if (t->primary != DB_NONE) db_primary_key(&(*incoming)[t->primary], &key);
    /* The conflict target: the INTEGER key or a UNIQUE map. */
    hit = s->conflict_unique ? db_unique_find(*(db_unique_t **)ds_vec_at(&t->uniques, s->conflict_unique - 1), *incoming) :
          db_keymap_get(&t->index, &key);
    if (!hit) {
        db_row_slot_t slot;
        if (t->last_id == DB_ROW_ID_MAX)
            return db_fail(s->db, DB_LIMIT, 0, "table row ID space exhausted");
        if (generate) {
            status = db_generate(s, *incoming);
            if (status != DB_OK) return status;
        }
        if (t->primary != DB_NONE && db_keymap_contains(&t->index, &key))
            return db_primary_violation(s->db, t, &(*incoming)[t->primary]);
        slot.stored = *incoming;
        slot.id = t->last_id + 1;
        change->kind = ST_INSERT;
        change->first = pos = ds_vec_size(&t->rows);
        ds_vec_init(&change->items, sizeof(*incoming), &s->db->context);
        if (ds_vec_push(&change->items, incoming) != DS_OK ||
            ds_vec_push(&t->rows, &slot) != DS_OK) return db_alloc_error(s->db);
        if (t->primary != DB_NONE && db_keymap_insert(&t->index, &key, pos) != DS_OK) {
            ds_vec_pop(&t->rows, NULL);
            return db_alloc_error(s->db);
        }
        if (db_rows_keyed(t)) {
            status = db_unique_insert(s->db, t, slot.stored, pos);
            if (status != DB_OK) {
                if (t->primary != DB_NONE) db_keymap_remove(&t->index, &key, NULL);
                ds_vec_pop(&t->rows, NULL);
                return status;
            }
        }
        if (t->primary != DB_NONE) db_note_key(s->db, t, &key);
        t->last_id = slot.id;
        *incoming = NULL; /* The table now owns this pending row. */
        return DB_OK;
    }
    change->kind = ST_UPDATE;
    /* An edit inside an INSERT, whose own bumps count as appends. */
    t->write_serial++;
    ds_vec_init(&change->items, sizeof(edit), &s->db->context);
    width = ds_vec_size(&t->columns);
    edit.position = *hit;
    s->left_id = db_slot(t, *hit)->id;
    status = db_row_load(s->db, t, db_slot(t, edit.position), &edit.before);
    if (status != DB_OK) return status;
    status = db_upsert_image(s, change, &edit, *incoming, 1);
    if (status != DB_OK) return status;
    if (ds_vec_push(&change->items, &edit) != DS_OK) {
        release_image(s->db, edit.before, edit.after, width);
        return db_alloc_error(s->db);
    }
    if (db_rows_keyed(t) || db_compare_values(&edit.before[t->primary], &edit.after[t->primary])) {
        status = db_apply_edits(s->db, change, 0);
        if (status != DB_OK) release_image(s->db, edit.before, edit.after, width);
        return status;
    }
    db_slot(t, edit.position)->stored = edit.after;
    return DB_OK;
}

db_status_t db_upsert_start(db_stmt_t *s, db_upsert_t *u)
{
    int before;
    u->mark = ds_vec_size(&s->db->journal);
    u->rows = 0;
    ds_vec_init(&u->made, sizeof(db_change_t), &s->db->context);
    before = db_trigger_before_function(s);
    if (before < 0) return s->db->error.code;
    /* Without BEFORE trigger functions or functions that change data, its
     * changes go to the journal as they are made, nothing coming between. */
    u->per_row = before;
    u->direct = !before && !db_calls_writer(s) && !(s->insert_source && db_calls_writer(s->insert_source));
    return DB_OK;
}

db_status_t db_upsert_row(db_stmt_t *s, db_value_t **incoming, int generate, db_upsert_t *u)
{
    db_change_t one, *change;
    db_row_slot_t *slot;
    db_status_t status;
    change = u->direct ? (db_change_t *)ds_vec_emplace(&s->db->journal) : &one;
    if (!change) return db_alloc_error(s->db);
    memset(change, 0, sizeof(*change));
    change->made_by = s;
    status = upsert_one(s, incoming, change, generate);
    if (status != DB_OK) {
        ds_vec_destroy(&change->items);
        if (u->direct) ds_vec_pop(&s->db->journal, NULL);
        return status == DB_DONE ? DB_OK : status;
    }
    /* Else its change is journaled at the end: the statements of the
     * BEFORE triggers of rows to come journal theirs first. */
    if (!u->direct && ds_vec_push(&u->made, &one) != DS_OK) {
        db_undo_rows(s->db, &one);
        return db_alloc_error(s->db);
    }
    u->rows++;
    if (!s->returning) return DB_OK;
    /* A failure here is undone at the end. Subqueries read the table as
     * this row left it. */
    if (s->sources) db_clear_sources(s);
    slot = db_slot(s->table, change->kind == ST_INSERT ? change->first :
                   ((db_edit_t *)ds_vec_at(&change->items, 0))->position);
    s->left_id = slot->id;
    return db_return_row(s, db_row_get(s->db, s->table, slot));
}

db_status_t db_upsert_end(db_stmt_t *s, db_upsert_t *u, db_status_t status)
{
    size_t i, own, changed;
    changed = ds_vec_size(&u->made);
    own = u->direct ? u->mark : ds_vec_size(&s->db->journal);
    if (changed && ds_vec_reserve(&s->db->journal, own + changed) != DS_OK) {
        /* Not journaled: its rows are taken back here, the rest below. */
        while (changed) db_undo_rows(s->db, (db_change_t *)ds_vec_at(&u->made, --changed));
        if (status == DB_OK) status = db_alloc_error(s->db);
    }
    for (i = 0; i < changed; i++) (void)ds_vec_push(&s->db->journal, ds_vec_at(&u->made, i));
    ds_vec_destroy(&u->made);
    if (status == DB_OK && u->rows) {
        if (db_references_involved(s->db, s->table)) status = db_enforce_references(s->db, own);
        if (status == DB_OK) status = db_check_overlaps(s->db, own);
        if (status == DB_OK) status = db_version_history(s->db, own);
        if (status == DB_OK && !s->db->transaction) status = db_finish_transaction(s->db);
    }
    if (status == DB_OK) s->changes = u->rows;
    if (status != DB_OK) db_undo_to(s->db, u->mark);
    return status;
}
