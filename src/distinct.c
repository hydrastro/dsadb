#include "internal.h"

/* COUNT sorts its arguments with duplicate elimination. SUM retains the
 * first source ordinal for each value and replays those values in ordinal
 * order, preserving the existing checked-addition overflow semantics.
 *
 * Before any sorting, COUNT, SUM and BIT_XOR remove duplicates with a hash
 * set while the distinct values fit in half the sort budget: values keeps
 * them in first-occurrence order, so folding them in that order is the
 * replay the sort would make. Past the budget they move to the sort, in
 * the same order, and the rest of the input follows them there.
 *
 * COUNT of integers (INTEGER, BIGINT, DECIMAL of scale 0) or of DOUBLEs
 * keeps 64-bit keys instead, eight bytes a value, and counts the distinct
 * ones of a radix sort at the group's end: no hashing, no comparisons. A
 * value of another kind, or keys past half the sort budget, send the keys
 * (as values) to the hash or the sort, and the input follows them. */
typedef struct db_distinct_run {
    db_stmt_t sort;
    db_order_t keys[2];
    db_value_t cells[2];
    int hashing;
    ds_vec_t values;
    db_map_t index;
    db_text_block_t *text;
    char *cursor;
    size_t room, text_bytes, absorbed, extra_input;
    int keying;                    /* COUNT's keys: 1 integers, 2 DOUBLEs; 0 none. */
    ds_vec_t wide;                 /* Their keys, in arrival order. */
} db_distinct_run_t;

/* Text of the hashed values, bump-allocated from blocks of 4 KiB or more. */
static char *keep_text(db_stmt_t *s, db_distinct_run_t *run, const char *data, size_t size)
{
    db_text_block_t *block;
    size_t chunk;
    char *text;
    if (size > run->room) {
        chunk = size > 4096 ? size : 4096;
        block = (db_text_block_t *)db_alloc(s->db, sizeof(*block) + chunk);
        if (!block) return NULL;
        block->next = run->text;
        block->size = chunk;
        run->text = block;
        run->cursor = (char *)(block + 1);
        run->room = chunk;
        run->text_bytes += sizeof(*block) + chunk;
    }
    text = run->cursor;
    memcpy(text, data, size);
    run->cursor += size;
    run->room -= size;
    return text;
}

static unsigned long position_hash(const void *key, void *user)
{
    const db_distinct_run_t *run;
    run = (const db_distinct_run_t *)user;
    return db_tuple_hash((const db_value_t *)run->values.data + *(const size_t *)key, 1);
}

static bool position_equal(const void *a, const void *b, void *user)
{
    const db_value_t *values;
    values = (const db_value_t *)((const db_distinct_run_t *)user)->values.data;
    return db_compare_values(values + *(const size_t *)a, values + *(const size_t *)b) == 0;
}

static int hashable(const db_aggregate_t *agg)
{
    return agg->kind == AGG_COUNT || agg->kind == AGG_COUNT_IF || agg->kind == AGG_SUM ||
           agg->kind == AGG_BIT_XOR;
}

static db_status_t open_hash(db_stmt_t *s, db_distinct_run_t *run)
{
    ds_vec_init(&run->values, sizeof(db_value_t), &s->db->context);
    if (db_map_init_spec(&run->index, s->db->settings[DB_SETTING_DISTINCT_MAP], sizeof(size_t), 0, position_hash,
                         position_equal, run, &s->db->context) != DS_OK) {
        ds_vec_destroy(&run->values);
        return db_alloc_error(s->db);
    }
    run->hashing = 1;
    return DB_OK;
}

static void close_hash(db_stmt_t *s, db_distinct_run_t *run)
{
    if (!run->hashing) return;
    db_map_destroy(&run->index);
    ds_vec_destroy(&run->values);
    db_free_text(s->db, &run->text);
    run->text_bytes = run->absorbed = run->room = 0;
    run->hashing = 0;
}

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
    if (!replay) total->input_rows += part->input_rows + ((db_distinct_run_t *)sort)->extra_input;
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
    ds_vec_destroy(&agg->distinct_run->wide);
    close_hash(s, agg->distinct_run);
    close_run(&agg->distinct_run->sort);
    db_free(s->db, agg->distinct_run);
    agg->distinct_run = NULL;
}

static db_status_t sort_add(db_stmt_t *s, db_aggregate_t *agg, db_distinct_run_t *run,
                            const db_value_t *value)
{
    size_t ordinal;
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

/* Move the hashed values to the sort in first-occurrence order; the
 * duplicates the hash removed still count as sort input. */
static db_status_t spill_hash(db_stmt_t *s, db_aggregate_t *agg, db_distinct_run_t *run)
{
    size_t i, count;
    db_status_t status;
    count = run->values.size;
    db_map_destroy(&run->index);
    run->extra_input += run->absorbed - count;
    run->sort.sort_stats.duplicates_removed += run->absorbed - count;
    status = DB_OK;
    for (i = 0; i < count && status == DB_OK; i++)
        status = sort_add(s, agg, run, (const db_value_t *)run->values.data + i);
    ds_vec_destroy(&run->values);
    db_free_text(s->db, &run->text);
    run->text_bytes = run->absorbed = run->room = 0;
    run->hashing = 0;
    return status;
}

/* DB_OK when the hash took the value, DB_DONE when it now goes to the sort. */
static db_status_t hash_add(db_stmt_t *s, db_aggregate_t *agg, db_distinct_run_t *run,
                            const db_value_t *value)
{
    size_t n, need;
    ds_status_t added;
    db_value_t *slot;
    char *text;
    db_status_t status;
    n = run->values.size;
    need = db_is_string(value->type) ? value->u.basic.text.size : 0;
    if (db_is_collection(value->type) ||
        (n + 1) * 2 * (sizeof(db_value_t) + sizeof(size_t) + 1) + run->text_bytes + need > s->sort_memory / 2) {
        status = spill_hash(s, agg, run);
        return status == DB_OK ? DB_DONE : status;
    }
    slot = (db_value_t *)ds_vec_emplace(&run->values);
    if (!slot) goto failed;
    *slot = *value;
    added = db_map_insert(&run->index, &n, NULL);
    if (added == DS_EXISTS) {
        ds_vec_pop(&run->values, NULL);
        run->absorbed++;
        return DB_OK;
    }
    if (added != DS_OK) {
        ds_vec_pop(&run->values, NULL);
        goto failed;
    }
    if (need) {
        text = keep_text(s, run, slot->u.basic.text.data, need);
        if (!text) {
            db_map_remove(&run->index, &n, NULL);
            ds_vec_pop(&run->values, NULL);
            goto failed;
        }
        slot->u.basic.text.data = text;
    } else if (db_is_string(slot->type)) slot->u.basic.text.data = "";
    run->absorbed++;
    return DB_OK;
failed:
    /* Out of memory: the sort can still spill to disk. */
    status = db_alloc_error(s->db);
    if (status != DB_LIMIT) return status;
    db_clear_error(s->db);
    status = spill_hash(s, agg, run);
    return status == DB_OK ? DB_DONE : status;
}

/* A key back as a value: an INTEGER or BIGINT, or a DOUBLE. */
static void key_value(int keying, unsigned long key, db_value_t *out)
{
    const unsigned long sign = 1UL << 31 << 31 << 1;
    unsigned long m;
    int i;
    db_value_clear(out);
    if (keying == 2) {
        key = key & sign ? key & ~sign : ~key;
        out->type = DB_DOUBLE;
        memcpy(&out->u.real, &key, sizeof(out->u.real));
        return;
    }
    if (key >= sign - ((unsigned long)DB_INTEGER_MAX + 1UL) && key <= sign + (unsigned long)DB_INTEGER_MAX) {
        out->type = DB_INTEGER;
        out->u.basic.integer = key >= sign ? (long)(key - sign) : -(long)(sign - key);
        return;
    }
    out->type = DB_BIGINT;
    out->u.num.negative = (unsigned char)(key < sign);
    m = key >= sign ? key - sign : sign - key;
    for (i = 0; m; i++) {
        out->u.num.pair[i] = (unsigned char)(m % 100UL);
        m /= 100UL;
    }
}

static db_status_t value_add(db_stmt_t *s, db_aggregate_t *agg, db_distinct_run_t *run, const db_value_t *value);

/* The keys go on as values to the hash or the sort. */
static db_status_t unkey(db_stmt_t *s, db_aggregate_t *agg, db_distinct_run_t *run)
{
    size_t i, n;
    int keying;
    db_value_t value;
    db_status_t status;
    keying = run->keying;
    run->keying = 0;
    n = ds_vec_size(&run->wide);
    status = DB_OK;
    for (i = 0; i < n && status == DB_OK; i++) {
        key_value(keying, ((unsigned long *)ds_vec_data(&run->wide))[i], &value);
        status = value_add(s, agg, run, &value);
    }
    ds_vec_clear(&run->wide);
    return status;
}

static void radix_keys(unsigned long *items, size_t n, unsigned long *scratch)
{
    size_t counts[8][256], *count, i, pass, sum, c;
    unsigned long *from, *to, *swap;
    unsigned int shift;
    memset(counts, 0, sizeof(counts));
    for (i = 0; i < n; i++)
        for (pass = 0; pass < 8; pass++) counts[pass][(items[i] >> (8 * pass)) & 255]++;
    from = items;
    to = scratch;
    for (pass = 0; pass < 8; pass++) {
        count = counts[pass];
        shift = (unsigned int)(8 * pass);
        if (count[(from[0] >> shift) & 255] == n) continue;
        for (i = sum = 0; i < 256; i++) { c = count[i]; count[i] = sum; sum += c; }
        for (i = 0; i < n; i++) to[count[(from[i] >> shift) & 255]++] = from[i];
        swap = from; from = to; to = swap;
    }
    if (from != items) memcpy(items, from, n * sizeof(*items));
}

static int compare_keys(const void *a, const void *b)
{
    unsigned long x, y;
    x = *(const unsigned long *)a;
    y = *(const unsigned long *)b;
    return x < y ? -1 : x > y;
}

/* COUNT's keys of the group: sorted, their distinct ones counted. */
static db_status_t fold_keys(db_stmt_t *s, db_distinct_run_t *run, db_value_t *state)
{
    unsigned long *keys, *scratch;
    size_t n, i, distinct;
    keys = (unsigned long *)ds_vec_data(&run->wide);
    n = ds_vec_size(&run->wide);
    distinct = 0;
    if (n) {
        scratch = (unsigned long *)db_alloc(s->db, n * sizeof(*scratch));
        if (scratch) {
            radix_keys(keys, n, scratch);
            db_free(s->db, scratch);
        } else {
            db_clear_error(s->db);
            qsort(keys, n, sizeof(*keys), compare_keys);
        }
        distinct = 1;
        for (i = 1; i < n; i++) distinct += keys[i] != keys[i - 1];
    }
    s->distinct_sort_stats.input_rows += n;
    s->distinct_sort_stats.duplicates_removed += n - distinct;
    ds_vec_clear(&run->wide);
    run->keying = 0;
    if (state->type != DB_INTEGER) {
        db_value_clear(state);
        state->type = DB_INTEGER;
    }
    if (distinct > (size_t)(DB_INTEGER_MAX - state->u.basic.integer))
        return db_fail(s->db, DB_RANGE, 0, "COUNT exceeds INTEGER range");
    state->u.basic.integer += (long)distinct;
    return DB_OK;
}

db_status_t db_distinct_add(db_stmt_t *s, db_aggregate_t *agg, const db_value_t *value)
{
    db_distinct_run_t *run;
    unsigned long key;
    run = agg->distinct_run;
    if (!run) {
        run = (db_distinct_run_t *)db_alloc(s->db, sizeof(*run));
        if (!run) return db_alloc_error(s->db);
        init_run(s, run, agg->kind == AGG_SUM ? 2 : 1, 0);
        run->hashing = 0;
        run->text = NULL;
        run->cursor = NULL;
        run->room = run->text_bytes = run->absorbed = run->extra_input = 0;
        run->keying = 0;
        ds_vec_init(&run->wide, sizeof(unsigned long), &s->db->context);
        agg->distinct_run = run;
    }
    if (!run->keying && agg->kind == AGG_COUNT && sizeof(unsigned long) >= 8 && !run->hashing &&
        !ds_vec_size(&run->wide) && !run->sort.sort_stats.input_rows && !run->extra_input)
        run->keying = value->type == DB_DOUBLE ? 2 : db_wide_key(value, DB_BIGINT, &key) ? 1 : 0;
    if (run->keying) {
        if (db_wide_key(value, run->keying == 2 ? DB_DOUBLE : DB_BIGINT, &key) &&
            (ds_vec_size(&run->wide) + 1) * sizeof(unsigned long) <= s->sort_memory / 2) {
            if (ds_vec_push(&run->wide, &key) == DS_OK) return DB_OK;
            db_clear_error(s->db);
        }
        {
            db_status_t status;
            status = unkey(s, agg, run);
            if (status != DB_OK) return status;
        }
    }
    return value_add(s, agg, run, value);
}

static db_status_t value_add(db_stmt_t *s, db_aggregate_t *agg, db_distinct_run_t *run, const db_value_t *value)
{
    db_status_t status;
    if (!run->hashing && hashable(agg) && !run->sort.sort_stats.input_rows && !run->extra_input) {
        status = open_hash(s, run);
        if (status != DB_OK) return status;
    }
    if (run->hashing) {
        status = hash_add(s, agg, run, value);
        if (status != DB_DONE) return status;
    }
    return sort_add(s, agg, run, value);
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
    db_distinct_run_t replay, *run;
    const db_value_t *row;
    db_value_t previous;
    db_status_t status;
    size_t i;
    run = agg->distinct_run;
    sort = &run->sort;
    if (run->keying) return fold_keys(s, run, state);
    if (run->hashing) {
        /* Everything fit the hash: fold in first-occurrence order. */
        status = DB_OK;
        for (i = 0; i < run->values.size && status == DB_OK; i++)
            status = db_fold_value(s, agg, state, ((const db_value_t *)run->values.data)[i]);
        s->distinct_sort_stats.input_rows += run->absorbed;
        s->distinct_sort_stats.duplicates_removed += run->absorbed - run->values.size;
        close_hash(s, run);
        return status;
    }
    if (!sort->sort_stats.input_rows) { run->extra_input = 0; return DB_OK; }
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
    run->extra_input = 0;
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
