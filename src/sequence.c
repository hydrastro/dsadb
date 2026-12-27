#include "internal.h"

/* Sequence numbers are exact BIGINT values, so the arithmetic is the same
 * on 32-bit and 64-bit hosts. A sequence's type only bounds its values. */

db_status_t db_sequence_bigint(db_t *db, const db_value_t *value, db_value_t *out)
{
    db_column_t column;
    if (!db_is_numeric(value->type) || value->type == DB_DOUBLE)
        return db_fail(db, DB_TYPE, 0, "sequence options require exact numbers");
    memset(&column, 0, sizeof(column));
    column.type = DB_BIGINT;
    return db_numeric_assign(db, &column, value, out);
}

static db_status_t number(db_t *db, const char *text, db_value_t *out)
{
    int negative;
    negative = text[0] == '-';
    if (negative) text++;
    return db_parse_number(db, text, strlen(text), negative, DB_BIGINT, 0, out);
}

/* The range of the sequence's data type. */
static db_status_t type_bounds(db_t *db, db_type_t type, int smallint, db_value_t *low, db_value_t *high)
{
    db_status_t status;
    if (type == DB_BIGINT) {
        status = number(db, "-9223372036854775808", low);
        return status == DB_OK ? number(db, "9223372036854775807", high) : status;
    }
    status = number(db, smallint ? "-32768" : "-2147483648", low);
    return status == DB_OK ? number(db, smallint ? "32767" : "2147483647", high) : status;
}

static int sign(const db_value_t *v)
{
    db_value_t zero;
    db_value_clear(&zero);
    zero.type = DB_INTEGER;
    return db_compare_values(v, &zero);
}

/* Apply CREATE or ALTER SEQUENCE options. ALTER starts from the existing
 * state; a changed direction or type resets bounds that were not given. */
db_status_t db_sequence_define(db_t *db, db_sequence_t *seq, const db_sequence_def_t *def,
                               const db_sequence_t *base)
{
    db_sequence_t next;
    db_value_t low, high, one;
    db_status_t status;
    int ascending;
    memset(&next, 0, sizeof(next));
    if (base) next = *base;
    else {
        next.type = DB_BIGINT;
        status = number(db, "1", &next.increment);
        if (status != DB_OK) return status;
    }
    if (def->has_type) {
        next.type = def->type;
        next.smallint = def->smallint;
    }
    status = type_bounds(db, next.type, next.smallint, &low, &high);
    if (status != DB_OK) return status;
    if (def->has_increment) next.increment = def->increment;
    if (!sign(&next.increment)) return db_fail(db, DB_RANGE, 0, "INCREMENT must not be zero");
    ascending = sign(&next.increment) > 0;
    status = number(db, ascending ? "1" : "-1", &one);
    if (status != DB_OK) return status;
    if (def->has_min) next.minimum = def->minimum;
    else if (!base || def->no_min || def->has_type || def->has_increment) next.minimum = ascending ? one : low;
    if (def->has_max) next.maximum = def->maximum;
    else if (!base || def->no_max || def->has_type || def->has_increment) next.maximum = ascending ? high : one;
    if (db_compare_values(&next.minimum, &low) < 0 || db_compare_values(&next.maximum, &high) > 0)
        return db_fail(db, DB_RANGE, 0, "sequence bounds exceed its data type");
    if (db_compare_values(&next.minimum, &next.maximum) >= 0)
        return db_fail(db, DB_RANGE, 0, "MINVALUE must be less than MAXVALUE");
    if (def->has_start) next.start = def->start;
    else if (!base) next.start = ascending ? next.minimum : next.maximum;
    if (db_compare_values(&next.start, &next.minimum) < 0 || db_compare_values(&next.start, &next.maximum) > 0)
        return db_fail(db, DB_RANGE, 0, "START is outside the sequence bounds");
    if (def->has_cycle) next.cycle = def->cycle;
    if (!base || def->restart) {
        next.current = def->has_restart_value ? def->restart_value : next.start;
        next.called = 0;
        if (db_compare_values(&next.current, &next.minimum) < 0 ||
            db_compare_values(&next.current, &next.maximum) > 0)
            return db_fail(db, DB_RANGE, 0, "RESTART is outside the sequence bounds");
    }
    /* A new definition needs a new reservation in the WAL. */
    next.has_reserved = 0;
    *seq = next;
    return DB_OK;
}

/* The value as the sequence's own type. */
db_status_t db_sequence_value(db_t *db, const db_sequence_t *seq, const db_value_t *value, db_value_t *out)
{
    db_column_t column;
    memset(&column, 0, sizeof(column));
    column.type = seq->type;
    column.smallint = seq->smallint;
    return db_numeric_assign(db, &column, value, out);
}

/* Live databases log a reservation 32 steps ahead before handing out a
 * value beyond the previous one; replay resumes after it. */
static db_status_t reserve(db_t *db, db_table_t *owner, db_sequence_t *seq)
{
    db_value_t step, ahead, thirty_two;
    db_sequence_t logged;
    db_status_t status;
    int ascending;
    db_value_clear(&ahead);
    if (!db->live) return DB_OK;
    ascending = sign(&seq->increment) > 0;
    if (seq->has_reserved && (ascending ? db_compare_values(&seq->current, &seq->reserved) <= 0 :
                                         db_compare_values(&seq->current, &seq->reserved) >= 0))
        return DB_OK;
    status = number(db, "32", &thirty_two);
    if (status == DB_OK) status = db_apply(db, OP_MUL, &seq->increment, &thirty_two, 0, &step);
    if (status == DB_OK) status = db_apply(db, OP_ADD, &seq->current, &step, 0, &ahead);
    if (status != DB_OK) {
        db_clear_error(db);
        ahead = ascending ? seq->maximum : seq->minimum;
    }
    if (ascending ? db_compare_values(&ahead, &seq->maximum) > 0 : db_compare_values(&ahead, &seq->minimum) < 0)
        ahead = ascending ? seq->maximum : seq->minimum;
    logged = *seq;
    logged.current = ahead;
    logged.called = 1;
    status = db_live_sequence(db, owner, &logged);
    if (status != DB_OK) return status;
    seq->reserved = ahead;
    seq->has_reserved = 1;
    return DB_OK;
}

/* A paged store's sequences: a reader's do not move, and a paged writer's
 * commits carry no sequence's state (its log is the transactions' own
 * segments, a resident store logs a sequence's apart), so a resident
 * writer advances them. */
static db_status_t paged_sequence(db_t *db)
{
    if (!db->writer) return db_fail(db, DB_STATE, 0, "paged database is read-only");
    return db_fail_state(db, "55000", DB_STATE, 0, "a paged writer does not advance sequences: give the values, or "
                         "write with a resident writer");
}

db_status_t db_sequence_next(db_t *db, db_table_t *owner, db_sequence_t *seq, db_value_t *out)
{
    db_value_t value;
    db_status_t status;
    int ascending, beyond;
    if (db->read_store) return paged_sequence(db);
    /* A copy's sequence lags the primary's (writeset.c): the primary draws. */
    if (db->reader_copy && !db->applying) return db_reader_refuses(db, "a sequence");
    ascending = sign(&seq->increment) > 0;
    if (!seq->called) value = seq->current;
    else {
        beyond = db_apply(db, OP_ADD, &seq->current, &seq->increment, 0, &value) != DB_OK;
        if (beyond) db_clear_error(db);
        else beyond = ascending ? db_compare_values(&value, &seq->maximum) > 0 :
                                  db_compare_values(&value, &seq->minimum) < 0;
        if (beyond) {
            if (!seq->cycle)
                return db_fail(db, DB_RANGE, 0, ascending ? "sequence reached its maximum value" :
                                                            "sequence reached its minimum value");
            value = ascending ? seq->minimum : seq->maximum;
        }
    }
    status = db_sequence_value(db, seq, &value, out);
    if (status != DB_OK) return status;
    seq->current = value;
    seq->called = 1;
    status = reserve(db, owner, seq);
    if (status != DB_OK) return status;
    seq->last = value;
    seq->has_last = 1;
    return DB_OK;
}

/* SETVAL: the next value follows `value` when called, else is `value`. */
db_status_t db_sequence_set(db_t *db, db_table_t *owner, db_sequence_t *seq, const db_value_t *value,
                            int called, db_value_t *out)
{
    db_value_t number_value;
    db_status_t status;
    if (db->read_store) return paged_sequence(db);
    status = db_sequence_bigint(db, value, &number_value);
    if (status != DB_OK) return status;
    if (db_compare_values(&number_value, &seq->minimum) < 0 ||
        db_compare_values(&number_value, &seq->maximum) > 0)
        return db_fail(db, DB_RANGE, 0, "SETVAL is outside the sequence bounds");
    status = db_sequence_value(db, seq, &number_value, out);
    if (status != DB_OK) return status;
    seq->current = number_value;
    seq->called = called;
    seq->has_reserved = 0;
    if (db->live) {
        /* Log the exact state: a later value may be lower than a reservation. */
        status = db_live_sequence(db, owner, seq);
        if (status != DB_OK) return status;
        seq->reserved = number_value;
        seq->has_reserved = 1;
    }
    return DB_OK;
}

/* A decoded state: exact bounds of its type, nonzero step, values inside. */
int db_sequence_valid(db_t *db, const db_sequence_t *seq)
{
    db_value_t low, high;
    if ((seq->type != DB_INTEGER && seq->type != DB_BIGINT) || (seq->smallint && seq->type != DB_INTEGER))
        return 0;
    if (type_bounds(db, seq->type, seq->smallint, &low, &high) != DB_OK) { db_clear_error(db); return 0; }
    return seq->start.type == DB_BIGINT && seq->increment.type == DB_BIGINT && seq->minimum.type == DB_BIGINT &&
           seq->maximum.type == DB_BIGINT && seq->current.type == DB_BIGINT && sign(&seq->increment) != 0 &&
           db_compare_values(&seq->minimum, &low) >= 0 && db_compare_values(&seq->maximum, &high) <= 0 &&
           db_compare_values(&seq->minimum, &seq->maximum) < 0 &&
           db_compare_values(&seq->start, &seq->minimum) >= 0 && db_compare_values(&seq->start, &seq->maximum) <= 0 &&
           db_compare_values(&seq->current, &seq->minimum) >= 0 && db_compare_values(&seq->current, &seq->maximum) <= 0;
}

db_sequence_t *db_sequence_copy(db_t *db, const db_sequence_t *seq)
{
    db_sequence_t *copy;
    copy = (db_sequence_t *)db_alloc(db, sizeof(*copy));
    if (copy) *copy = *seq;
    return copy;
}

db_status_t db_create_sequence(db_t *db, const char *name, const db_sequence_def_t *def, db_table_t **out)
{
    db_table_t *table;
    db_status_t status;
    if (ds_rh_map_contains(&db->catalog, &name))
        return db_fail(db, DB_CONSTRAINT, 0, "table already exists");
    status = db_make_table(db, name, NULL, 0, &table);
    if (status != DB_OK) return status;
    table->sequence = (db_sequence_t *)db_calloc(db, 1, sizeof(*table->sequence));
    if (!table->sequence) { db_table_destroy(db, table); return db_alloc_error(db); }
    status = db_sequence_define(db, table->sequence, def, NULL);
    if (status != DB_OK) { db_table_destroy(db, table); return status; }
    if (ds_rh_map_insert(&db->catalog, &table->name, &table) != DS_OK) {
        db_table_destroy(db, table);
        return db_alloc_error(db);
    }
    db_note_name(db, table->name);
    *out = table;
    return DB_OK;
}
