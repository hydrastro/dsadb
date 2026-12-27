#include "internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* ---- ranges: values a primary and its engine threads' copies share ------- */

/* The next value of a range, 0 when it has none (spent or dead). *low: a
 * quarter or less is left. */
static int range_take(db_t *db, db_sequence_range_t *r, db_value_t *out, int *low)
{
    db_value_t next;
    int took;
    r->lock.lock(r->lock.user);
    took = r->open && !r->dead;
    if (took) {
        *out = r->next;
        if (!db_compare_values(&r->next, &r->end)) r->open = 0;
        else if (db_apply(db, OP_ADD, &r->next, &r->step, 0, &next) != DB_OK) {
            db_clear_error(db);
            r->open = 0;
        } else r->next = next;
        if (r->left) r->left--;
    }
    *low = !r->open || r->dead || r->left * 4 <= r->size;
    r->lock.unlock(r->lock.user);
    return took;
}

/* A primary's range holds the sequence's next values while the sequence's
 * state is the range's end (only the primary's own thread moves either). */
static int range_current(const db_sequence_t *seq, const db_sequence_range_t *r)
{
    return !r->dead && seq->called && !db_compare_values(&seq->current, &r->end) &&
           !db_compare_values(&seq->increment, &r->step);
}

void db_sequence_range_release(db_sequence_range_t *range)
{
    int last;
    if (!range) return;
    range->lock.lock(range->lock.user);
    last = --range->refs == 0;
    range->lock.unlock(range->lock.user);
    if (last) free(range);
}

/* The last value a range handed out, as the sequence's state: what the
 * next NEXTVAL follows (the pool's lock held). 0 when it handed none out
 * of a sequence never drawn before. */
static int handed_out(db_t *db, const db_sequence_t *seq, const db_sequence_range_t *r, db_value_t *out)
{
    int inside;
    inside = db_apply(db, OP_SUB, &r->next, &seq->increment, 0, out) == DB_OK;
    if (!inside) db_clear_error(db);
    else inside = db_compare_values(out, &seq->minimum) >= 0 && db_compare_values(out, &seq->maximum) <= 0;
    if (!inside) *out = r->next;
    return inside;
}

void db_sequence_range_drop(db_t *db, db_table_t *t)
{
    db_sequence_range_t *r;
    r = t->range;
    if (!r) return;
    t->range = NULL;
    if (!db->reader_copy) {
        r->lock.lock(r->lock.user);
        r->dead = 1;
        r->open = 0;
        r->lock.unlock(r->lock.user);
    }
    db_sequence_range_release(r);
}

void db_sequence_settle(db_t *db, db_table_t *t)
{
    db_sequence_range_t *r;
    db_sequence_t *seq;
    r = t->range;
    seq = t->sequence ? t->sequence : t->identity;
    if (!r) return;
    if (!db->reader_copy && seq) {
        /* Taken back and dead at once: no copy draws in between. */
        r->lock.lock(r->lock.user);
        if (r->open && range_current(seq, r)) seq->called = handed_out(db, seq, r, &seq->current);
        r->dead = 1;
        r->open = 0;
        r->lock.unlock(r->lock.user);
    }
    db_sequence_range_drop(db, t);
}

int db_sequence_shown(db_t *db, const db_table_t *t, const db_sequence_t *seq, db_value_t *out)
{
    db_sequence_range_t *r;
    int called;
    r = t->range;
    *out = seq->current;
    called = seq->called;
    if (r && !db->reader_copy) {
        r->lock.lock(r->lock.user);
        if (r->open && range_current(seq, r)) called = handed_out(db, seq, r, out);
        r->lock.unlock(r->lock.user);
    }
    return called;
}

/* An engine thread's copy draws from its table's range, only in a write
 * it captures; without one, or with one spent or low, it wants. */
static db_status_t draw_range(db_t *db, db_table_t *owner, db_sequence_t *seq, db_value_t *out)
{
    db_value_t value;
    int low;
    if (!(db->reader_copy & DB_COPY_WRITES)) return db_reader_refuses(db, "a sequence");
    db->sequences_drawn = 1;
    if (!owner || !owner->range || !range_take(db, owner->range, &value, &low)) {
        seq->range_wanted = 1;
        return db_reader_refuses(db, "a sequence without values handed to this copy");
    }
    if (low) seq->range_wanted = 1;
    if (!seq->range_drawn) {
        seq->range_first = value;
        seq->range_count = 0;
    }
    seq->range_drawn = 1;
    seq->range_count++;
    seq->last = value;
    seq->has_last = 1;
    return db_sequence_value(db, seq, &value, out);
}

/* The values a copy's write drew, range_first to last by the step, back:
 * when they were the range's latest, one run no one else drew in. */
static void give_back(db_t *db, db_sequence_range_t *r, const db_sequence_t *seq)
{
    db_value_t steps, span, expect, after;
    int after_ok;
    char text[32];
    sprintf(text, "%lu", seq->range_count - 1);
    if (number(db, text, &steps) != DB_OK || db_apply(db, OP_MUL, &r->step, &steps, 0, &span) != DB_OK ||
        db_apply(db, OP_ADD, &seq->range_first, &span, 0, &expect) != DB_OK ||
        db_compare_values(&expect, &seq->last)) {
        db_clear_error(db);
        return;
    }
    after_ok = db_apply(db, OP_ADD, &seq->last, &r->step, 0, &after) == DB_OK;
    if (!after_ok) db_clear_error(db);
    r->lock.lock(r->lock.user);
    if (!r->dead && (r->open ? after_ok && !db_compare_values(&r->next, &after) :
                     !db_compare_values(&r->next, &seq->last) && !db_compare_values(&r->end, &seq->last))) {
        r->next = seq->range_first;
        r->open = 1;
        r->left += seq->range_count;
    }
    r->lock.unlock(r->lock.user);
}

void db_reader_write_undraw(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    if (!db || !(db->reader_copy & DB_COPY_WRITES) || !db->sequences_drawn) return;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        db_sequence_t *seq;
        t = *(db_table_t **)value;
        seq = t->sequence ? t->sequence : t->identity;
        if (!seq || !seq->range_drawn || !seq->range_count || !t->range) continue;
        give_back(db, t->range, seq);
        seq->range_drawn = 0;
    }
}

db_status_t db_sequence_next(db_t *db, db_table_t *owner, db_sequence_t *seq, db_value_t *out)
{
    db_value_t value;
    db_status_t status;
    int ascending, beyond, spent;
    if (db->read_store) return paged_sequence(db);
    /* A copy's sequence lags the primary's (writeset.c): it draws only
     * from the values the primary shares with it. */
    if (db->reader_copy && !db->applying) return draw_range(db, owner, seq, out);
    spent = 0;
    if (owner && owner->range && !db->reader_copy) {
        /* Values shared with copies come first, in the one order. */
        int low;
        if (!range_current(seq, owner->range)) db_sequence_range_drop(db, owner);
        else if (range_take(db, owner->range, &value, &low)) {
            status = db_sequence_value(db, seq, &value, out);
            if (status != DB_OK) return status;
            seq->last = value;
            seq->has_last = 1;
            return DB_OK;
        } else spent = 1;
    }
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
    if (spent && owner->range) {
        /* A spent range's end follows the sequence, for its next part;
         * one a copy's values came back to meanwhile is dead (below this
         * value, they would come out of order). */
        db_sequence_range_t *r;
        int reopened;
        r = owner->range;
        r->lock.lock(r->lock.user);
        reopened = r->open;
        if (!reopened) r->next = r->end = value;
        r->lock.unlock(r->lock.user);
        if (reopened) db_sequence_range_drop(db, owner);
    }
    status = reserve(db, owner, seq);
    if (status != DB_OK) return status;
    seq->last = value;
    seq->has_last = 1;
    return DB_OK;
}

static db_sequence_t *named_sequence(db_t *db, const char *name, db_table_t **owner)
{
    db_table_t **found;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
    if (!found) return NULL;
    *owner = *found;
    return (*found)->sequence ? (*found)->sequence : (*found)->identity;
}

/* The next value NEXTVAL would give, from the sequence's own state;
 * *wrapped when a cycling sequence starts over. */
static db_status_t next_value(db_t *db, const db_sequence_t *seq, db_value_t *out, int *wrapped)
{
    int ascending, beyond;
    *wrapped = 0;
    if (!seq->called) {
        *out = seq->current;
        return DB_OK;
    }
    ascending = sign(&seq->increment) > 0;
    beyond = db_apply(db, OP_ADD, &seq->current, &seq->increment, 0, out) != DB_OK;
    if (beyond) db_clear_error(db);
    else beyond = ascending ? db_compare_values(out, &seq->maximum) > 0 : db_compare_values(out, &seq->minimum) < 0;
    if (beyond && !seq->cycle)
        return db_fail(db, DB_RANGE, 0, ascending ? "sequence reached its maximum value" :
                                                    "sequence reached its minimum value");
    if (beyond) {
        *out = ascending ? seq->minimum : seq->maximum;
        *wrapped = 1;
    }
    return DB_OK;
}

db_status_t db_sequence_range(db_t *db, const char *name, unsigned long first, unsigned long most,
                              const db_range_lock_t *lock, db_sequence_range_t **out)
{
    db_table_t *owner;
    db_sequence_t *seq;
    db_sequence_range_t *r;
    db_value_t value, end, span, steps;
    db_status_t status;
    unsigned long count;
    int ascending, wanted, wrapped;
    char text[32];
    if (out) *out = NULL;
    if (!db || !name || !first || !lock || !lock->lock || !lock->unlock) return DB_ERROR;
    db_clear_error(db);
    if (db->read_store || db->reader_copy || db->standby || db->fenced)
        return db_fail(db, DB_STATE, 0, "only a primary shares sequences' values");
    seq = named_sequence(db, name, &owner);
    if (!seq || owner->temporary || owner->detached) return db_fail(db, DB_NOT_FOUND, 0, "unknown sequence");
    r = owner->range;
    if (r && !range_current(seq, r)) {
        db_sequence_range_drop(db, owner);
        r = NULL;
    }
    if (!r) {
        r = (db_sequence_range_t *)calloc(1, sizeof(*r));
        if (!r) return db_alloc_error(db);
        r->lock = *lock;
        r->refs = 1;
        r->step = seq->increment;
        owner->range = r;
    }
    r->lock.lock(r->lock.user);
    wanted = !r->open || r->left * 4 <= r->size;
    r->lock.unlock(r->lock.user);
    if (wanted) {
        /* count more values: the first after the sequence's state, the
         * last count - 1 steps on, short of the bound. A part never wraps:
         * a cycling sequence's next starts over once the last is spent. */
        count = r->size ? r->size * 2 : first;
        if (count > most && most >= first) count = most;
        status = next_value(db, seq, &value, &wrapped);
        if (status != DB_OK) return status;
        if (wrapped && r->open) wanted = 0;
    }
    if (wanted) {
        ascending = sign(&seq->increment) > 0;
        sprintf(text, "%lu", count - 1);
        status = number(db, text, &steps);
        if (status == DB_OK) status = db_apply(db, OP_MUL, &seq->increment, &steps, 0, &span);
        if (status == DB_OK) status = db_apply(db, OP_ADD, &value, &span, 0, &end);
        if (status != DB_OK) {
            db_clear_error(db);
            end = ascending ? seq->maximum : seq->minimum;
        }
        if (ascending ? db_compare_values(&end, &seq->maximum) > 0 : db_compare_values(&end, &seq->minimum) < 0)
            end = ascending ? seq->maximum : seq->minimum;
        seq->current = end;
        seq->called = 1;
        status = reserve(db, owner, seq);
        if (status != DB_OK) return status;
        r->lock.lock(r->lock.user);
        if (!r->open) r->next = value;
        r->end = end;
        r->left += count;
        r->size = count;
        r->open = 1;
        r->lock.unlock(r->lock.user);
    }
    if (out) {
        r->lock.lock(r->lock.user);
        r->refs++;
        r->lock.unlock(r->lock.user);
        *out = r;
    }
    return DB_OK;
}

db_status_t db_reader_range(db_t *db, const char *name, db_sequence_range_t *range)
{
    db_table_t *owner;
    db_sequence_t *seq;
    if (!db || !name || !range) return DB_ERROR;
    db_clear_error(db);
    seq = db->reader_copy ? named_sequence(db, name, &owner) : NULL;
    if (!seq || owner->range == range) {
        /* Not this copy's to take (yet), or taken. */
        db_sequence_range_release(range);
        return seq ? DB_OK : db_fail(db, DB_NOT_FOUND, 0, "unknown sequence");
    }
    db_sequence_range_drop(db, owner);
    owner->range = range;
    return DB_OK;
}

db_status_t db_reader_ranges_wanted(db_t *db, void (*fn)(void *user, const char *name, int has), void *user)
{
    size_t cursor;
    const void *key;
    void *value;
    if (!db || !fn) return DB_ERROR;
    /* Only a write that drew, or tried to, wants. */
    if (!db->sequences_drawn) return DB_OK;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        db_sequence_t *seq;
        int has;
        t = *(db_table_t **)value;
        seq = t->sequence ? t->sequence : t->identity;
        if (!seq || !seq->range_wanted) continue;
        seq->range_wanted = 0;
        has = 0;
        if (t->range) {
            t->range->lock.lock(t->range->lock.user);
            has = !t->range->dead;
            t->range->lock.unlock(t->range->lock.user);
        }
        fn(user, t->name, has);
    }
    return DB_OK;
}

void db_sequence_ranges_return(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    if (!db || db->reader_copy) return;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        /* The next NEXTVAL gives the range's next value. */
        if (t->range) db_sequence_settle(db, t);
    }
}

/* SETVAL: the next value follows `value` when called, else is `value`. */
db_status_t db_sequence_set(db_t *db, db_table_t *owner, db_sequence_t *seq, const db_value_t *value,
                            int called, db_value_t *out)
{
    db_value_t number_value;
    db_status_t status;
    if (db->read_store) return paged_sequence(db);
    /* Values shared with copies would come from before this. */
    if (owner) db_sequence_range_drop(db, owner);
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
