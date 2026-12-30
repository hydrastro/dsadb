#include "internal.h"
#include "jsonb.h"
#include <math.h>

/* LISTAGG, PERCENTILE_CONT, PERCENTILE_DISC and MODE see a group's inputs
 * in a defined order. Each group appends (keys..., ordinal, value, extra)
 * to a sort that may spill like any other; the ordinal keeps equal keys in
 * input order. The group's result is computed when it finishes. */
typedef struct db_ordered_run {
    db_stmt_t sort;
    db_order_t *keys;
    db_value_t *cells;
    unsigned long ordinal;
} db_ordered_run_t;

static void close_run(db_t *db, db_ordered_run_t *run)
{
    db_sort_close(&run->sort);
    ds_vec_destroy(&run->sort.results);
    ds_vec_destroy(&run->sort.order);
    db_free(db, run->keys);
    db_free(db, run->cells);
    db_free(db, run);
}

void db_ordered_close(db_stmt_t *s, db_aggregate_t *agg)
{
    if (!agg->ordered || !agg->ordered->run) return;
    close_run(s->db, agg->ordered->run);
    agg->ordered->run = NULL;
}

static db_status_t open_run(db_stmt_t *s, db_ordered_t *o)
{
    db_ordered_run_t *run;
    db_order_t key;
    db_stmt_t *sort;
    size_t i, width;
    width = o->count + 3;
    run = (db_ordered_run_t *)db_calloc(s->db, 1, sizeof(*run));
    if (!run) return db_alloc_error(s->db);
    run->keys = (db_order_t *)db_calloc(s->db, o->count + 1, sizeof(*run->keys));
    run->cells = (db_value_t *)db_calloc(s->db, width, sizeof(*run->cells));
    if (!run->keys || !run->cells) {
        db_free(s->db, run->keys);
        db_free(s->db, run->cells);
        db_free(s->db, run);
        return db_alloc_error(s->db);
    }
    sort = &run->sort;
    sort->db = s->db;
    sort->sort_memory = s->sort_memory;
    sort->temp_directory = s->temp_directory;
    sort->candidate = run->cells;
    sort->result_width = width;
    ds_vec_init(&sort->results, width * sizeof(db_value_t), &s->db->context);
    ds_vec_init_buffer(&sort->order, sizeof(key), run->keys, o->count + 1);
    memset(&key, 0, sizeof(key));
    for (i = 0; i <= o->count; i++) {
        key.slot = i;
        key.descending = i < o->count && o->descending[i];
        key.nulls_first = i < o->count ? o->nulls_first[i] : 1;
        ds_vec_push(&sort->order, &key);
    }
    o->run = run;
    return DB_OK;
}

db_status_t db_ordered_inputs(db_stmt_t *s, db_aggregate_t *agg, const db_value_t *row, db_value_t *cells)
{
    db_ordered_t *o;
    size_t i;
    db_status_t status;
    o = agg->ordered;
    for (i = 0; i < o->count; i++) {
        status = db_eval(s, o->keys[i], row, &cells[i]);
        if (status != DB_OK) return status;
    }
    db_value_clear(&cells[o->count]);
    return o->extra ? db_eval(s, o->extra, row, &cells[o->count]) : DB_OK;
}

/* NULL values do not contribute to an ordered aggregate, but for the
 * rows of ARRAY_AGG (10.9), which become NULL elements: its extra input,
 * the constant 1, marks a row that FILTER kept. */
db_status_t db_ordered_add(db_stmt_t *s, db_aggregate_t *agg, const db_value_t *value,
                           const db_value_t *inputs)
{
    db_ordered_t *o;
    db_ordered_run_t *run;
    db_status_t status;
    o = agg->ordered;
    if (value->type == DB_NULL && ((agg->kind != AGG_ARRAY_AGG && !DB_DOCUMENT_ARRAY_AGG(agg->kind)) ||
                                   inputs[o->count].type == DB_NULL))
        return DB_OK;
    if (!o->run) {
        status = open_run(s, o);
        if (status != DB_OK) return status;
    }
    run = o->run;
    if (run->ordinal > (unsigned long)LONG_MAX)
        return db_fail(s->db, DB_LIMIT, 0, "ordered aggregate input exceeds host range");
    memcpy(run->cells, inputs, o->count * sizeof(*run->cells));
    db_value_clear(&run->cells[o->count]);
    run->cells[o->count].type = DB_INTEGER;
    run->cells[o->count].u.basic.integer = (long)run->ordinal++;
    run->cells[o->count + 1] = *value;
    run->cells[o->count + 2] = inputs[o->count];
    return db_sort_append(&run->sort, run->cells);
}

typedef struct text_buffer {
    char *data;
    size_t size, capacity;
} text_buffer_t;

static db_status_t buffer_append(db_t *db, text_buffer_t *b, const db_text_t *text)
{
    char *grown;
    size_t capacity;
    if (!text->size) return DB_OK;
    if (text->size > DB_NONE - b->size - 1) return db_fail(db, DB_LIMIT, 0, "LISTAGG result exceeds host range");
    if (b->size + text->size + 1 > b->capacity) {
        capacity = b->capacity ? b->capacity : 64;
        while (capacity < b->size + text->size + 1)
            capacity = capacity > DB_NONE / 2 ? b->size + text->size + 1 : capacity * 2;
        grown = (char *)db_alloc(db, capacity);
        if (!grown) return db_alloc_error(db);
        if (b->size) memcpy(grown, b->data, b->size);
        db_free(db, b->data);
        b->data = grown;
        b->capacity = capacity;
    }
    memcpy(b->data + b->size, text->data, text->size);
    b->size += text->size;
    b->data[b->size] = '\0';
    return DB_OK;
}

/* The separator before each element comes from that element's row. */
static db_status_t finish_listagg(db_stmt_t *s, db_ordered_t *o, db_value_t *out)
{
    const db_value_t *row;
    db_value_t previous;
    text_buffer_t b;
    db_status_t status;
    int first;
    memset(&b, 0, sizeof(b));
    db_value_clear(&previous);
    first = 1;
    while ((status = db_sort_next_record(&o->run->sort, &row)) == DB_ROW) {
        const db_value_t *value, *separator;
        value = &row[o->count + 1];
        separator = &row[o->count + 2];
        if (value->type != DB_TEXT) { status = db_fail(s->db, DB_TYPE, 0, "LISTAGG requires character input"); break; }
        if (separator->type != DB_NULL && separator->type != DB_TEXT) {
            status = db_fail(s->db, DB_TYPE, 0, "LISTAGG separator must be character"); break;
        }
        /* DISTINCT inputs are sorted by value, so duplicates are adjacent. */
        if (o->distinct && !first && !db_compare_values(&previous, value)) continue;
        if (!first && separator->type == DB_TEXT) {
            status = buffer_append(s->db, &b, &separator->u.basic.text);
            if (status != DB_OK) break;
        }
        status = buffer_append(s->db, &b, &value->u.basic.text);
        if (status != DB_OK) break;
        if (o->distinct) {
            /* Keep a copy: a spilled record is replaced by the next read. */
            db_value_release(s->db, &previous);
            previous.type = DB_TEXT;
            previous.u.basic.text.size = value->u.basic.text.size;
            previous.u.basic.text.data = db_copy(s->db, value->u.basic.text.data, value->u.basic.text.size);
            if (!previous.u.basic.text.data) { db_value_clear(&previous); status = db_alloc_error(s->db); break; }
        }
        first = 0;
    }
    db_value_release(s->db, &previous);
    if (status != DB_DONE) { db_free(s->db, b.data); return status; }
    if (!b.data) {
        b.data = (char *)db_alloc(s->db, 1);
        if (!b.data) return db_alloc_error(s->db);
        b.data[0] = '\0';
    }
    out->type = DB_TEXT;
    out->u.basic.integer = 0;
    out->u.basic.text.data = b.data;
    out->u.basic.text.size = b.size;
    return DB_OK;
}

/* ARRAY_AGG and COLLECT: the values in order; FUSION: all their elements;
 * INTERSECTION: the elements every multiset has, as often as each has them. */
static db_status_t finish_collection(db_stmt_t *s, db_aggregate_t *agg, db_value_t *out)
{
    db_ordered_t *o;
    db_collector_t c;
    db_value_t common, next, previous;
    const db_value_t *row;
    db_status_t status;
    int type, first, seen;
    o = agg->ordered;
    memset(&c, 0, sizeof(c));
    db_value_clear(&common);
    db_value_clear(&previous);
    first = 1;
    seen = 0;
    db_aggregate_type(s->db, agg->kind, agg->argument->type, 0, &type);
    while ((status = db_sort_next_record(&o->run->sort, &row)) == DB_ROW) {
        const db_value_t *value;
        value = &row[o->count + 1];
        if (o->distinct && agg->kind == AGG_ARRAY_AGG) {
            /* ARRAY_AGG (DISTINCT v): sorted by value, so duplicates
             * (NULLs among them) are adjacent. */
            if (seen && (previous.type == DB_NULL ? value->type == DB_NULL :
                         value->type != DB_NULL && !db_compare_values(&previous, value))) continue;
            db_value_release(s->db, &previous);
            previous = *value;
            if (db_is_string(value->type)) {
                previous.u.basic.text.data = db_copy(s->db, value->u.basic.text.data, value->u.basic.text.size);
                if (!previous.u.basic.text.data) {
                    db_value_clear(&previous);
                    status = db_alloc_error(s->db);
                    break;
                }
            }
            seen = 1;
        }
        if (agg->kind == AGG_INTERSECTION) {
            if (first) status = db_collection_intersect(s->db, type, value, value, &common);
            else {
                status = db_collection_intersect(s->db, type, &common, value, &next);
                db_value_release(s->db, &common);
                common = next;
            }
            first = 0;
        } else if (agg->kind == AGG_FUSION) status = db_collector_add_all(s, &c, value);
        else status = db_collector_add(s, &c, db_element_type(type), value);
        if (status != DB_OK) break;
    }
    db_value_release(s->db, &previous);
    if (status != DB_DONE) {
        db_free(s->db, c.data);
        db_value_release(s->db, &common);
        return status;
    }
    if (agg->kind == AGG_INTERSECTION) { *out = common; return DB_OK; }
    return db_collector_finish(s->db, &c, type, out);
}

/* jsonb_agg's or json_agg's array of the group's values, or
 * jsonb_object_agg's or json_object_agg's object of its pairs, in their
 * order. */
static db_status_t finish_jsonb(db_stmt_t *s, db_aggregate_t *agg, db_value_t *out)
{
    db_ordered_t *o;
    db_jsonb_builder_t b;
    const db_value_t *row;
    db_status_t status;
    db_value_t previous;
    int first;
    o = agg->ordered;
    db_value_clear(&previous);
    first = 1;
    db_jsonb_builder_start(s->db, &b, agg->kind);
    /* A composite argument's row type; a json one as the JSON it is. */
    b.shape = agg->shape;
    b.verbatim = agg->argument && agg->argument->small == DB_SMALL_PG + DB_PG_JSON;
    while ((status = db_sort_next_record(&o->run->sort, &row)) == DB_ROW) {
        const db_value_t *value;
        value = &row[o->count + 1];
        /* DISTINCT inputs are sorted by value, so duplicates are adjacent. */
        if (o->distinct && !first && !db_compare_values(&previous, value)) continue;
        db_jsonb_builder_add(&b, value);
        first = 0;
        if (o->distinct) {
            /* Keep a copy: a spilled record is replaced by the next read. */
            db_value_release(s->db, &previous);
            previous = *value;
            if (db_is_string(value->type)) {
                previous.u.basic.text.data = db_copy(s->db, value->u.basic.text.data, value->u.basic.text.size);
                if (!previous.u.basic.text.data) {
                    db_value_clear(&previous);
                    status = db_alloc_error(s->db);
                    break;
                }
            }
        }
    }
    db_value_release(s->db, &previous);
    if (status != DB_DONE) {
        db_jsonb_builder_drop(&b);
        return status;
    }
    return db_jsonb_builder_finish(&b, out);
}

/* The fraction is a direct argument: the same for every row of a group. */
static db_status_t fraction_of(db_stmt_t *s, const db_value_t *v, double *out)
{
    if (v->type == DB_NULL) return DB_DONE;
    if (!db_is_numeric(v->type)) return db_fail(s->db, DB_TYPE, 0, "percentile fraction must be numeric");
    *out = db_to_double(v);
    if (!(*out >= 0 && *out <= 1)) return db_fail(s->db, DB_RANGE, 0, "percentile fraction must be between 0 and 1");
    return DB_OK;
}

static db_status_t own_value(db_stmt_t *s, const db_value_t *in, db_value_t *out)
{
    *out = *in;
    if (in->type != DB_TEXT) return DB_OK;
    out->u.basic.text.data = db_copy(s->db, in->u.basic.text.data, in->u.basic.text.size);
    if (!out->u.basic.text.data) { db_value_clear(out); return db_alloc_error(s->db); }
    return DB_OK;
}

static db_status_t finish_percentile(db_stmt_t *s, db_aggregate_t *agg, db_value_t *out)
{
    db_ordered_t *o;
    const db_value_t *row;
    unsigned long n, position, lo, hi;
    double fraction, rank, low, high;
    db_status_t status;
    o = agg->ordered;
    n = o->run->ordinal;
    position = 0;
    lo = hi = 0;
    low = high = 0;
    fraction = 0;
    while ((status = db_sort_next_record(&o->run->sort, &row)) == DB_ROW) {
        if (!position) {
            status = fraction_of(s, &row[o->count + 2], &fraction);
            if (status == DB_DONE) return DB_OK;
            if (status != DB_OK) return status;
            if (agg->kind == AGG_PERCENTILE_CONT) {
                rank = fraction * (double)(n - 1);
                lo = (unsigned long)floor(rank);
                hi = (unsigned long)ceil(rank);
                if (hi >= n) hi = n - 1;
                if (lo > hi) lo = hi;
            } else {
                /* The first value whose cumulative distribution reaches the fraction. */
                rank = ceil(fraction * (double)n);
                lo = hi = rank < 1 ? 0 : (unsigned long)rank - 1;
                if (hi >= n) lo = hi = n - 1;
            }
        }
        if (agg->kind == AGG_PERCENTILE_DISC && position == lo) return own_value(s, &row[o->count + 1], out);
        if (position == lo) low = db_to_double(&row[o->count + 1]);
        if (position == hi) {
            high = db_to_double(&row[o->count + 1]);
            out->type = DB_DOUBLE;
            out->u.real = lo == hi ? low : low + (fraction * (double)(n - 1) - (double)lo) * (high - low);
            return DB_OK;
        }
        position++;
    }
    return status == DB_DONE ? DB_OK : status;
}

/* The most frequent value; the first in sort order wins a tie. */
static db_status_t finish_mode(db_stmt_t *s, db_ordered_t *o, db_value_t *out)
{
    const db_value_t *row;
    db_value_t current;
    unsigned long count, best;
    db_status_t status;
    db_value_clear(&current);
    count = best = 0;
    while ((status = db_sort_next_record(&o->run->sort, &row)) == DB_ROW) {
        if (count && !db_compare_values(&current, &row[o->count + 1])) count++;
        else {
            db_value_release(s->db, &current);
            status = own_value(s, &row[o->count + 1], &current);
            if (status != DB_OK) break;
            count = 1;
        }
        if (count > best) {
            best = count;
            db_value_release(s->db, out);
            status = own_value(s, &current, out);
            if (status != DB_OK) break;
        }
    }
    db_value_release(s->db, &current);
    if (status == DB_DONE) return DB_OK;
    db_value_release(s->db, out);
    return status;
}

static void big_count(db_value_t *v, unsigned long n)
{
    size_t i;
    db_value_clear(v);
    v->type = DB_BIGINT;
    for (i = 0; n; i++) {
        v->u.num.pair[i] = (unsigned char)(n % 100UL);
        n /= 100UL;
    }
}

static int same_keys(const db_value_t *a, const db_value_t *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (a[i].type == DB_NULL || b[i].type == DB_NULL) {
            if (a[i].type != b[i].type) return 0;
        } else if (db_compare_values(&a[i], &b[i])) return 0;
    }
    return 1;
}

/* The hypothetical row sorts first among its peers: its ordinal is -1. The
 * group's rows before it give RANK; their distinct keys give DENSE_RANK;
 * its peers after it complete CUME_DIST. */
static db_status_t finish_hypothetical(db_stmt_t *s, db_aggregate_t *agg, db_value_t *out)
{
    db_ordered_t *o;
    const db_value_t *row;
    db_value_t held[DB_MAX_COLUMNS], hypothesis[DB_MAX_COLUMNS];
    unsigned long n, before, peers, distinct;
    size_t i;
    int found, have;
    db_status_t status;
    o = agg->ordered;
    n = o->run->ordinal;
    before = peers = distinct = 0;
    found = have = 0;
    status = DB_OK;
    while (status == DB_OK && (status = db_sort_next_record(&o->run->sort, &row)) == DB_ROW) {
        status = DB_OK;
        if (row[o->count].u.basic.integer < 0) {
            found = 1;
            for (i = 0; i < o->count && status == DB_OK; i++) {
                status = own_value(s, &row[i], &hypothesis[i]);
                if (status != DB_OK) {
                    while (i-- > 0) db_value_release(s->db, &hypothesis[i]);
                    found = 0;
                }
            }
        } else if (!found) {
            before++;
            if (agg->kind != AGG_HYPOTHETICAL_DENSE_RANK || (have && same_keys(held, row, o->count))) continue;
            for (i = 0; have && i < o->count; i++) db_value_release(s->db, &held[i]);
            have = 0;
            for (i = 0; i < o->count && status == DB_OK; i++) {
                status = own_value(s, &row[i], &held[i]);
                if (status != DB_OK) while (i-- > 0) db_value_release(s->db, &held[i]);
            }
            if (status == DB_OK) have = 1;
            distinct++;
        } else if (same_keys(hypothesis, row, o->count)) peers++;
        else status = DB_DONE;
    }
    for (i = 0; have && i < o->count; i++) db_value_release(s->db, &held[i]);
    for (i = 0; found && i < o->count; i++) db_value_release(s->db, &hypothesis[i]);
    if (status != DB_DONE) return status;
    db_value_clear(out);
    switch (agg->kind) {
    case AGG_HYPOTHETICAL_RANK: case AGG_HYPOTHETICAL_DENSE_RANK:
        big_count(out, (agg->kind == AGG_HYPOTHETICAL_RANK ? before : distinct) + 1);
        break;
    case AGG_HYPOTHETICAL_PERCENT_RANK:
        out->type = DB_DOUBLE;
        out->u.real = n ? (double)before / (double)n : 0.0;
        break;
    default:
        out->type = DB_DOUBLE;
        out->u.real = ((double)before + (double)peers + 1.0) / ((double)n + 1.0);
        break;
    }
    return DB_OK;
}

/* The direct arguments read no row: one value for the whole group. */
static db_status_t add_hypothesis(db_stmt_t *s, db_ordered_t *o)
{
    db_ordered_run_t *run;
    size_t i;
    db_status_t status;
    run = o->run;
    for (i = 0; i < o->count; i++) {
        status = db_eval(s, o->direct[i], NULL, &run->cells[i]);
        if (status != DB_OK) return status;
    }
    db_value_clear(&run->cells[o->count]);
    run->cells[o->count].type = DB_INTEGER;
    run->cells[o->count].u.basic.integer = -1;
    db_value_clear(&run->cells[o->count + 1]);
    db_value_clear(&run->cells[o->count + 2]);
    return db_sort_append(&run->sort, run->cells);
}

static db_status_t finish_one(db_stmt_t *s, db_aggregate_t *agg, db_value_t *out)
{
    db_ordered_t *o;
    db_ordered_run_t *run;
    db_status_t status;
    o = agg->ordered;
    run = o->run;
    db_value_clear(out);
    if (DB_HYPOTHETICAL(agg->kind) && (!run || !run->ordinal)) {
        /* Alone, the hypothetical row ranks first. */
        if (agg->kind <= AGG_HYPOTHETICAL_DENSE_RANK) big_count(out, 1);
        else {
            out->type = DB_DOUBLE;
            out->u.real = agg->kind == AGG_HYPOTHETICAL_CUME_DIST ? 1.0 : 0.0;
        }
        return DB_OK;
    }
    if (!run || !run->ordinal) return DB_OK;
    status = DB_HYPOTHETICAL(agg->kind) ? add_hypothesis(s, o) : DB_OK;
    if (status == DB_OK) status = db_sort_finish(&run->sort);
    if (status == DB_OK) {
        if (agg->kind == AGG_LISTAGG) status = finish_listagg(s, o, out);
        else if (agg->kind >= AGG_ARRAY_AGG && agg->kind <= AGG_INTERSECTION) status = finish_collection(s, agg, out);
        else if (DB_DOCUMENT_AGG(agg->kind)) status = finish_jsonb(s, agg, out);
        else if (agg->kind == AGG_MODE) status = finish_mode(s, o, out);
        else if (DB_HYPOTHETICAL(agg->kind)) status = finish_hypothetical(s, agg, out);
        else status = finish_percentile(s, agg, out);
    }
    /* Reuse the run, with its vectors, for the next group. */
    db_sort_close(&run->sort);
    ds_vec_clear(&run->sort.results);
    run->sort.result_position = 0;
    memset(&run->sort.sort_stats, 0, sizeof(run->sort.sort_stats));
    run->ordinal = 0;
    return status;
}

db_status_t db_ordered_finish(db_stmt_t *s, db_value_t *state)
{
    size_t i;
    db_aggregate_t *agg;
    db_status_t status;
    if (!s->has_ordered) return DB_OK;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (!agg->ordered) continue;
        status = finish_one(s, agg, &state[i]);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}
