#include "internal.h"

/* COUNT sorts its arguments with duplicate elimination. SUM retains the
 * first source ordinal for each value and replays those values in ordinal
 * order, preserving the existing checked-addition overflow semantics. */
typedef struct db_distinct_run {
    db_stmt_t sort;
    db_order_t keys[2];
    db_value_t cells[2];
} db_distinct_run_t;

static void init_run(db_stmt_t *s, db_distinct_run_t *run, size_t width, size_t first)
{
    size_t i;
    db_order_t key;
    db_stmt_t *sort;
    memset(run, 0, sizeof(*run));
    sort = &run->sort;
    sort->db = s->db;
    sort->sort_memory = s->sort_memory;
    sort->temp_directory = s->temp_directory;
    sort->candidate = run->cells;
    sort->result_width = width;
    sort->sorted_distinct = width == 1;
    ds_vec_init(&sort->results, width * sizeof(db_value_t), &s->db->context);
    ds_vec_init_buffer(&sort->order, sizeof(key), run->keys, 2);
    memset(&key, 0, sizeof(key));
    key.nulls_first = 1;
    for (i = first; i < width; i++) {
        key.slot = i;
        ds_vec_push(&sort->order, &key);
    }
}

static void record_stats(db_stmt_t *s, db_stmt_t *sort, int replay)
{
    db_sort_stats_t *total, *part;
    total = &s->distinct_sort_stats;
    part = &sort->sort_stats;
    if (part->method > total->method) total->method = part->method;
    if (!replay) total->input_rows += part->input_rows;
    total->initial_runs += part->initial_runs;
    total->merge_passes += part->merge_passes;
    total->duplicates_removed += part->duplicates_removed;
}

static void close_run(db_stmt_t *sort)
{
    db_sort_close(sort);
    ds_vec_destroy(&sort->results);
    ds_vec_destroy(&sort->order);
}

void db_distinct_close(db_stmt_t *s, db_aggregate_t *agg)
{
    if (!agg->distinct_run) return;
    close_run(&agg->distinct_run->sort);
    db_free(s->db, agg->distinct_run);
    agg->distinct_run = NULL;
}

db_status_t db_distinct_add(db_stmt_t *s, db_aggregate_t *agg, const db_value_t *value)
{
    db_distinct_run_t *run;
    size_t ordinal;
    run = agg->distinct_run;
    if (!run) {
        run = (db_distinct_run_t *)db_alloc(s->db, sizeof(*run));
        if (!run) return db_alloc_error(s->db);
        init_run(s, run, agg->kind == AGG_SUM ? 2 : 1, 0);
        agg->distinct_run = run;
    }
    run->cells[0] = *value;
    if (agg->kind == AGG_SUM) {
        ordinal = run->sort.sort_stats.input_rows;
        if (ordinal > (size_t)LONG_MAX)
            return db_fail(s->db, DB_LIMIT, 0, "DISTINCT input ordinal exceeds host range");
        run->cells[1].type = DB_INTEGER;
        run->cells[1].u.basic.integer = (long)ordinal;
    }
    return db_sort_append(&run->sort, run->cells);
}

/* For a SUM that fits in RAM, compact and reorder the same DSA vector.
 * The initial order is (value, ordinal), so each retained row is the first
 * occurrence. The second sort orders the retained rows by ordinal alone. */
static db_status_t fold_memory_sum(db_stmt_t *s, db_aggregate_t *agg, db_value_t *state)
{
    db_distinct_run_t *run;
    ds_vec_t *rows;
    db_value_t *row, *previous;
    size_t i, kept, count;
    db_status_t status;
    run = agg->distinct_run;
    rows = &run->sort.results;
    count = ds_vec_size(rows);
    db_sort_records(s->db, rows, db_compare_order, &run->sort);
    kept = 0;
    for (i = 0; i < count; i++) {
        row = (db_value_t *)ds_vec_at(rows, i);
        if (kept) {
            previous = (db_value_t *)ds_vec_at(rows, kept - 1);
            if (!db_compare_values(previous, row)) continue;
        }
        if (i != kept) ds_vec_set(rows, kept, row);
        kept++;
    }
    run->sort.sort_stats.duplicates_removed += count - kept;
    ds_vec_resize(rows, kept, NULL);
    run->keys[0].slot = 1;
    db_sort_records(s->db, rows, db_compare_order, &run->sort);
    run->keys[0].slot = 0;
    for (i = 0; i < kept; i++) {
        row = (db_value_t *)ds_vec_at(rows, i);
        status = db_fold_value(s, agg, state, row[0]);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t fold_run(db_stmt_t *s, db_aggregate_t *agg, db_value_t *state)
{
    db_stmt_t *sort;
    db_distinct_run_t replay;
    const db_value_t *row;
    db_value_t previous;
    db_status_t status;
    sort = &agg->distinct_run->sort;
    if (!sort->sort_stats.input_rows) return DB_OK;
    /* A singleton needs neither sorting nor a second pass. */
    if (sort->sort_stats.input_rows == 1) {
        row = (const db_value_t *)ds_vec_at(&sort->results, 0);
        status = db_fold_value(s, agg, state, row[0]);
    } else if (agg->kind == AGG_SUM && !sort->spill) {
        status = fold_memory_sum(s, agg, state);
    } else {
        db_value_clear(&previous);
        init_run(s, &replay, 2, 1);
        status = db_sort_finish(sort);
        while (status == DB_OK && (status = db_sort_next_record(sort, &row)) == DB_ROW) {
            if (agg->kind != AGG_SUM) status = db_fold_value(s, agg, state, row[0]);
            else if (previous.type != DB_NULL && !db_compare_values(&previous, &row[0])) {
                sort->sort_stats.duplicates_removed++;
                status = DB_OK;
            } else {
                previous = row[0];
                status = db_sort_append(&replay.sort, row);
            }
        }
        if (status == DB_DONE) status = DB_OK;
        /* Free input storage before the second merge needs its workspace. */
        if (agg->kind == AGG_SUM) {
            db_sort_close(sort);
            ds_vec_destroy(&sort->results);
            if (status == DB_OK) status = db_sort_finish(&replay.sort);
            while (status == DB_OK && (status = db_sort_next_record(&replay.sort, &row)) == DB_ROW)
                status = db_fold_value(s, agg, state, row[0]);
            if (status == DB_DONE) status = DB_OK;
            record_stats(s, &replay.sort, 1);
        }
        close_run(&replay.sort);
    }
    record_stats(s, sort, 0);
    db_sort_close(sort);
    ds_vec_clear(&sort->results);
    sort->result_position = 0;
    memset(&sort->sort_stats, 0, sizeof(sort->sort_stats));
    return status;
}

db_status_t db_distinct_finish(db_stmt_t *s, db_value_t *state)
{
    size_t i;
    db_aggregate_t *agg;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (agg->distinct_run) {
            status = fold_run(s, agg, state + i);
            if (status != DB_OK) return status;
        }
    }
    return DB_OK;
}
