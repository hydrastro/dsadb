#include "internal.h"
#include <stdio.h>
#include <dsa/algorithms/hash.h>

/* All row and text references are borrowed under the statement's read guard. */
static db_status_t predicate(db_stmt_t *s, db_program_t *p, const db_value_t *row)
{
    return p ? db_test(s, p, row) : DB_ROW;
}

static db_status_t filter_prefix(db_stmt_t *s, db_stage_filter_t *filters, const db_value_t *row)
{
    db_status_t status;
    for (; filters; filters = filters->next) {
        status = predicate(s, filters->program, row);
        if (status == DB_DONE && s->profile) s->filtered_prefixes++;
        if (status != DB_ROW) return status;
    }
    return DB_ROW;
}

typedef struct db_join_hash {
    ds_swiss_map_t heads;          /* Key -> first one-based row slot. */
    size_t key_width;
    size_t *next;                  /* One-based links, zero terminates a chain. */
} db_join_hash_t;

static void drop_join_hash(db_t *db, db_join_t *join)
{
    if (!join->hash) return;
    ds_swiss_map_destroy(&join->hash->heads);
    db_free(db, join->hash->next);
    db_free(db, join->hash);
    join->hash = NULL;
}

void db_drop_join_hashes(db_stmt_t *s)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        db_join_t *join;
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        drop_join_hash(s->db, join);
        db_disk_join_close(s, join);
        db_disk_probe_close(s, join);
        db_free(s->db, join->right_matches);
        join->right_matches = NULL;
    }
}

/* Hash keys from either side share the same order and NULL rules. */
static const db_value_t *hash_key(const db_join_t *join, const db_value_t *row,
                                  int build, db_value_t *cells)
{
    const db_join_key_t *key;
    const db_value_t *cell;
    size_t n;
    n = 0;
    for (key = join->keys; key; key = key->next) {
        cell = row + (build ? key->right : key->left);
        if (!key->nulls_match && cell->type == DB_NULL) return NULL;
        if (join->key_count == 1) return cell;
        cells[n++] = *cell;
    }
    return cells;
}

static db_table_t *join_input(db_join_t *join)
{
    return join->paged_rows ? join->paged_rows : join->table;
}

static db_status_t build_join_hash(db_stmt_t *s, db_join_t *join)
{
    db_join_hash_t *hash;
    db_value_t *row;
    size_t i, *head;
    db_value_t cells[DB_MAX_COLUMNS];
    const db_value_t *key;
    bool inserted;
    hash = (db_join_hash_t *)db_calloc(s->db, 1, sizeof(*hash));
    join->hash = hash;
    if (!hash) return db_alloc_error(s->db);
    hash->key_width = join->key_count;
    if (db_tuple_map(s, &hash->heads, &hash->key_width, sizeof(*head)) != DB_OK)
        return s->db->error.code;
    i = ds_vec_size(&join_input(join)->rows);
    if (!i) return DB_OK;
    /* For an existence test on the hash key alone any representative
     * proves the match. Residual ON conditions still need duplicate chains. */
    if (!join->hidden || (join->on && join->on->op != OP_EQ && join->on->op != OP_NOT_DISTINCT)) {
        hash->next = (size_t *)db_calloc(s->db, i, sizeof(*hash->next));
        if (!hash->next) return db_alloc_error(s->db);
    }
    /* Reverse insertion preserves scan order within a duplicate-key chain. */
    while (i) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        i--;
        row = db_slot(join_input(join), i)->row;
        if (!row) continue;
        key = hash_key(join, row, 1, cells);
        if (!key) continue;
        head = (size_t *)ds_swiss_map_emplace(&hash->heads, key, &inserted);
        if (!head) return db_alloc_error(s->db);
        if (hash->next) hash->next[i] = inserted ? 0 : *head;
        *head = i + 1;
    }
    return DB_OK;
}

static db_value_t *right_candidate(db_join_t *join, const db_value_t *row, size_t *slot)
{
    size_t i, *hit;
    db_key_t key;
    db_value_t *right, cells[DB_MAX_COLUMNS];
    const db_value_t *tuple;
    if (join->hash) {
        if (join->position == DB_NONE) return NULL;
        i = join->position;
        if (!i) {
            tuple = hash_key(join, row, 0, cells);
            if (!tuple) return NULL;
            join->stats.hash_probes++;
            hit = (size_t *)ds_swiss_map_get(&join->hash->heads, tuple);
            if (!hit) return NULL;
            i = *hit;
        }
        i--;
        join->position = join->hash->next && join->hash->next[i] ? join->hash->next[i] : DB_NONE;
        *slot = i;
        return db_slot(join_input(join), i)->row;
    }
    if (join->probe != DB_NONE && join->hash_column == DB_NONE) {
        if (join->position || row[join->probe].type == DB_NULL) return NULL;
        join->position = 1;
        if (!db_primary_key(&row[join->probe],&key)) return NULL;
        hit = (size_t *)ds_rh_map_get(&join_input(join)->index, &key);
        if (!hit) return NULL;
        *slot = *hit;
        return db_slot(join_input(join), *hit)->row;
    }
    while (join->position < ds_vec_size(&join_input(join)->rows)) {
        i = join->position++;
        right = db_slot(join_input(join), i)->row;
        if (right) { *slot = i; return right; }
    }
    return NULL;
}

/* Rows in primary key order through the ordered key view; the key map
 * gives each key's slot and skips keys no longer stored. */
static db_status_t key_cursor_next(db_stmt_t *s, const db_value_t **row)
{
    const db_key_t *keys;
    size_t *slot, k, total;
    total = s->key_end - s->key_first;
    while (s->position < total) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        k = s->key_cursor > 0 ? s->key_first + s->position : s->key_end - 1 - s->position;
        s->position++;
        keys = (const db_key_t *)ds_vec_data(&s->table->key_order->keys);
        slot = (size_t *)ds_rh_map_get(&s->table->index, &keys[k]);
        if (!slot) continue;
        *row = db_slot(s->table, *slot)->row;
        s->left_id = db_slot(s->table, *slot)->id;
        return DB_ROW;
    }
    return DB_DONE;
}

static db_status_t left_next(db_stmt_t *s, const db_value_t **row)
{
    size_t first, total, i;
    db_table_t *input;
    if (s->compound) return db_set_next(s, row);
    if (s->table && s->table->disk && !(s->left_copy && s->range_active)) return db_disk_next(s, row);
    if (s->key_cursor) return key_cursor_next(s, row);
    if (s->series) {
        db_series_t *g;
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        g=s->series;
        if (g->done) return DB_DONE;
        g->cell[0].type=g->type;
        if (g->type==DB_DATE) g->cell[0].u.temporal.day=g->current;
        else g->cell[0].u.basic.integer=g->current;
        if (g->ordinal_name) {
            size_t k;
            unsigned char *digits;
            digits=g->cell[1].u.num.pair;
            for (k=0;k<sizeof(g->cell[1].u.num.pair);k++) {
                if (++digits[k]<100) break;
                digits[k]=0;
            }
        }
        *row=g->cell;
        if ((g->step>0 && g->current>DB_INTEGER_MAX-g->step) ||
            (g->step<0 && g->current<DB_INTEGER_MIN-g->step)) g->done=1;
        else {
            g->current+=g->step;
            g->done=g->step>0 ? g->current>g->stop : g->current<g->stop;
        }
        return DB_ROW;
    }
    first = 0;
    input = s->left_copy ? s->left_copy : s->table;
    total = input ? ds_vec_size(&input->rows) : 1;
    if (s->probe_list || s->range_active) total=s->probe_count;
    else if (s->lookup) total = s->point_row == DB_NONE ? 0 : 1;
    else if (s->lower_id || s->upper_id) {
        first = s->scan_first;
        total = s->scan_end - first;
    }
    while (s->position < total) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        if (s->probe_list || s->range_active) i=s->probe_slots[s->id_order<0 ? total-1-s->position : s->position];
        else if (s->lookup) i = s->point_row;
        else if (s->id_order < 0) i = first + (total - 1 - s->position);
        else i = first + s->position;
        s->position++;
        *row = input ? db_slot(input, i)->row : NULL;
        if (!input || *row) {
            s->left_id = input ? db_slot(input, i)->id : 0;
            return DB_ROW;
        }
    }
    return DB_DONE;
}

static int named_keys_match(db_join_t *join, const db_value_t *prefix, const db_value_t *right)
{
    db_join_key_t *key;
    for (key = join->keys; key; key = key->next) {
        if (prefix[key->left].type == DB_NULL || right[key->right].type == DB_NULL ||
            db_compare_values(prefix + key->left, right + key->right) != 0) return 0;
    }
    return 1;
}

static void fill_merged_keys(db_join_t *join, db_value_t *row)
{
    db_join_key_t *key;
    if (!join->natural && !join->using_columns) return;
    for (key = join->keys; key; key = key->next) {
        if (key->merged == DB_NONE) continue;
        row[key->merged] = row[key->left].type != DB_NULL && join->kind != JOIN_RIGHT ?
                           row[key->left] : row[join->start + key->right];
        db_widen(&row[key->merged], key->merged_type);
    }
}

/* A dense materialized row ordinal or a physical page ordinal can index the
 * bitmap. A preserving stage chooses one representation before its first hit. */
static db_status_t next_unmatched(db_stmt_t *s, db_join_t *join, const db_value_t **row)
{
    size_t slot;
    db_status_t status;
    db_table_t *input;
    if (join->table->disk && !join->paged_rows) join->streaming = 1;
    input = join_input(join);
    for (;;) {
        if (join->streaming) {
            status = db_disk_join_next(s, join, DB_NONE, row, &slot);
            if (status != DB_ROW) {
                db_disk_join_close(s, join);
                return status;
            }
        } else {
            if (join->unmatched_position >= ds_vec_size(&input->rows)) return DB_DONE;
            slot = join->unmatched_position++;
            *row = db_slot(input, slot)->row;
            if (!*row) continue;
            join->current_id = db_slot(input, slot)->id;
        }
        if (!join->right_matches || !(join->right_matches[slot/8] & (1U << (slot%8))))
            return DB_ROW;
    }
}

/* Drain right-preserving stages left to right. Each unmatched row supplies
 * a complete prefix to the remaining join stages. join_floor prevents
 * backtracking into the synthetic prefix after its suffix is exhausted. */
static db_status_t unmatched_right(db_stmt_t *s)
{
    size_t i;
    db_join_t *j;
    const db_value_t *row;
    db_status_t status;
    while (s->drain_join < ds_vec_size(&s->joins)) {
        j = (db_join_t *)ds_vec_at(&s->joins, s->drain_join);
        if (j->kind == JOIN_RIGHT || j->kind == JOIN_FULL) {
            status = next_unmatched(s, j, &row);
            if (status == DB_ROW) {
                s->left_id = 0;
                for (i = 0; i < s->drain_join; i++)
                    ((db_join_t *)ds_vec_at(&s->joins, i))->current_id = 0;
                memset(s->joined_row, 0, j->start * sizeof(*row));
                memcpy(s->joined_row+j->start, row, j->width * sizeof(*row));
                fill_merged_keys(j, s->joined_row);
                s->join_floor = s->drain_join+1;
                s->join_depth = s->join_floor;
                return DB_ROW;
            }
            if (status != DB_DONE) return status;
        }
        s->drain_join++;
    }
    return DB_DONE;
}

/* Ordered page intervals narrow a primary-key join probe to at most one
 * block. Repeated probes in that block share its projected rows and index. */
static db_status_t next_candidate(db_stmt_t *s, db_join_t *join,
                                  const db_value_t **row, size_t *slot)
{
    size_t block, bytes_per_row;
    const db_value_t *key;
    db_status_t status;
    if (join->table->disk) {
        block = DB_NONE;
        if (join->page_probe && !join->page_reader) {
            if (join->position) return DB_DONE;
            key = s->joined_row + join->probe;
            if (key->type == DB_NULL) return DB_DONE;
            block = db_disk_key_block(join->table, key);
            if (block == DB_NONE) return DB_DONE;
            /* The block cache answers without copying the block. */
            if (!join->streaming && join->kind != JOIN_RIGHT && join->kind != JOIN_FULL) {
                status = db_disk_probe(s, join, block, key, row, slot);
                if (status == DB_ROW || status == DB_DONE) {
                    join->position = 1;
                    return status;
                }
                if (status != DB_OK) return status;
            }
        }
        if (!join->paged_rows && !join->page_probe) {
            bytes_per_row = join->width * sizeof(db_value_t) + sizeof(db_row_slot_t);
            if (s->db->block_bytes && db_disk_count(join->table) <= DB_NONE / bytes_per_row)
                db_release_blocks(s->db, db_disk_count(join->table) * bytes_per_row);
            if (db_disk_count(join->table) > (s->db->config.memory_limit - s->db->used) / bytes_per_row)
                join->streaming = 1;
        }
        if (!join->streaming) {
            status = db_disk_join_rows(s, join, block);
            if (status == DB_LIMIT) {
                join->streaming = 1;
                db_clear_error(s->db);
            } else if (status != DB_OK) return status;
        }
        if (join->streaming)
            return db_disk_join_next(s, join, block, row, slot);
    }
    if (join->hash_column != DB_NONE && !join->hash && !join->scan_only) {
        status = build_join_hash(s, join);
        if (status == DB_LIMIT) {
            drop_join_hash(s->db, join);
            join->scan_only = 1;
            join->stats.hash_fallbacks++;
            db_clear_error(s->db);
        } else if (status != DB_OK) return status;
        else join->stats.hash_builds++;
    }
    *row = right_candidate(join, s->joined_row, slot);
    if (!*row) return DB_DONE;
    join->current_id = db_slot(join_input(join), *slot)->id;
    return DB_ROW;
}

/* The probe values of computed join keys for the current prefix. An
 * empty resident right input needs none: nothing can match. */
static db_status_t compute_keys(db_stmt_t *s, db_join_t *join)
{
    db_join_computed_t *computed;
    db_table_t *input;
    db_status_t status;
    input = join_input(join);
    for (computed = join->computed; computed; computed = computed->next) {
        if (!join->table->disk && ds_vec_size(&input->rows) == input->holes) {
            db_value_clear(&s->joined_row[computed->slot]);
            continue;
        }
        status = db_eval(s, computed->program, s->joined_row, &s->joined_row[computed->slot]);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* Resume the deepest join after a yield. A LEFT input can produce exactly
 * one null-extended row after all its right candidates fail ON. WHERE is
 * evaluated after ON matching and null extension for each required prefix. */
static db_status_t joined_next(db_stmt_t *s, const db_value_t **out)
{
    db_join_t *join;
    const db_value_t *row;
    db_value_t *dest;
    db_status_t status;
    size_t slot, count;
    slot = 0;
    for (;;) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        if (s->join_depth == s->join_floor) {
            status = left_next(s, &row);
            if (status == DB_ROW) {
                if (s->limit_left_id && s->left_id != s->limit_left_id) {
                    s->ties_done = 1;
                    return DB_DONE;
                }
                if (s->left_filters) {
                    status = filter_prefix(s, s->left_filters, row);
                    if (status == DB_DONE) continue;
                    if (status != DB_ROW) return status;
                }
                memcpy(s->joined_row, row, s->left_width * sizeof(*row));
            } else {
                if (status != DB_DONE || !s->preserves_right) return status;
                status = unmatched_right(s);
                if (status != DB_ROW) return status;
                if (s->join_floor == ds_vec_size(&s->joins)) { *out = s->joined_row; return DB_ROW; }
            }
            s->join_depth++;
        }
        join = (db_join_t *)ds_vec_at(&s->joins, s->join_depth - 1);
        dest = s->joined_row + join->start;
        row = NULL;
        if (join->lateral_stale && join->lateral_refs) {
            status = db_lateral_source(s, join);
            if (status != DB_OK) return status;
            join->lateral_stale = 0;
        }
        if (join->computed && !join->position && !join->extended) {
            status = compute_keys(s, join);
            if (status != DB_OK) return status;
        }
        if (!join->extended && (join->probe == DB_NONE || join->nulls_match ||
                               s->joined_row[join->probe].type != DB_NULL)) {
            status = next_candidate(s, join, &row, &slot);
            if (status != DB_ROW && status != DB_DONE) return status;
            if (status == DB_DONE) row = NULL;
        }
        if (row) {
            join->stats.candidates++;
            if ((join->natural || join->using_columns) && !join->hash &&
                !named_keys_match(join, s->joined_row, row)) continue;
            memcpy(dest, row, join->width * sizeof(*row));
            status = predicate(s, join->predicate, s->joined_row);
            if (status == DB_DONE) continue;
            if (status != DB_ROW) return status;
            if (join->kind == JOIN_RIGHT || join->kind == JOIN_FULL) {
                if (!join->right_matches) {
                    count = join->streaming ? db_disk_slots(join->table) :
                            ds_vec_size(&join_input(join)->rows);
                    join->right_matches = (unsigned char *)db_calloc(s->db, count/8 + (count%8 != 0), 1);
                    if (!join->right_matches) return db_alloc_error(s->db);
                }
                join->right_matches[slot/8] |= (unsigned char)(1U << (slot%8));
            }
            join->stats.matches++;
            join->matched = 1;
            if (join->kind == JOIN_SEMI || join->kind == JOIN_ANTI) {
                /* No right values survive this stage, including borrowed
                 * page-backed text. Stop probing this prefix on its first match. */
                memset(dest, 0, join->width * sizeof(*dest));
                join->current_id = 0;
                join->extended = 1;
                if (join->kind == JOIN_ANTI) continue;
            }
        } else if ((join->kind == JOIN_LEFT || join->kind == JOIN_FULL || join->kind == JOIN_ANTI) && !join->matched && !join->extended) {
            memset(dest, 0, join->width * sizeof(*dest));
            join->extended = 1;
            join->current_id = 0;
        } else {
            db_disk_join_close(s, join);
            join->position = 0;
            join->matched = join->extended = 0;
            join->lateral_stale = 1;
            s->join_depth--;
            continue;
        }
        fill_merged_keys(join, s->joined_row);
        if (join->output_filters) {
            status = filter_prefix(s, join->output_filters, s->joined_row);
            if (status == DB_DONE) continue;
            if (status != DB_ROW) return status;
        }
        if (s->join_depth == ds_vec_size(&s->joins)) {
            *out = s->joined_row;
            return DB_ROW;
        }
        s->join_depth++;
    }
}

static db_status_t source_next(db_stmt_t *s, const db_value_t **out)
{
    db_status_t status;
    do {
        if (s->group_cursor || s->hashing_groups || (s->transient_rows && !s->hash_view)) db_rewind_text(s);
        status = s->joined_row ? joined_next(s, out) : left_next(s, out);
        if (status != DB_ROW) return status;
        if (s->probe_exact) return DB_ROW;
        status = predicate(s, s->predicate, *out);
    } while (status == DB_DONE);
    if (status == DB_ROW && s->hash_view) {
        size_t i;
        memcpy(s->hash_view, *out, s->input_width * sizeof(**out));
        for (i = 0; i < s->input_width; i++) {
            db_value_t *v;
            char *text;
            v = &s->hash_view[i];
            if (!db_is_string(v->type)) continue;
            text = (char *)db_text_alloc(s, v->u.basic.text.size + 1);
            if (!text) return db_alloc_error(s->db);
            memcpy(text, v->u.basic.text.data, v->u.basic.text.size);
            v->u.basic.text.data = text;
        }
        *out = s->hash_view;
    }
    return status;
}

static db_status_t project(db_stmt_t *s, size_t i, const db_value_t *row, db_value_t *out)
{
    db_projection_t *p;
    p = (db_projection_t *)ds_vec_at(&s->projections, i);
    return db_eval(s, p->program, row, out);
}

static db_status_t project_list(db_stmt_t *s, const db_value_t *row, db_value_t *values)
{
    size_t i;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&s->projections); i++) {
        status = project(s, i, row, &values[i]);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* Return ROW for a new tuple and DONE for one already in the set. */
static db_status_t admit(db_stmt_t *s, ds_swiss_map_t *set, const db_value_t *tuple)
{
    ds_status_t status;
    if (ds_swiss_map_contains(set, tuple)) return DB_DONE;
    status = ds_swiss_map_insert(set, tuple, NULL);
    return status == DS_OK ? DB_ROW : db_alloc_error(s->db);
}

/* A grouped top-N tuple carries its text allocation after the packed cells.
 * Eviction releases it; fetching transfers ownership to the public batch. */
static void pop_best(db_stmt_t *s, int largest, int emit)
{
    const void *item;
    db_text_block_t *text;
    text = NULL;
    if (s->owns_heap_text) {
        item = largest ? ds_min_max_heap_peek_max(&s->best) : ds_min_max_heap_peek_min(&s->best);
        memcpy(&text, (const char *)item + s->results.elem_size, sizeof(text));
    }
    if (largest) ds_min_max_heap_pop_max(&s->best, NULL);
    else ds_min_max_heap_pop_min(&s->best, emit ? s->candidate : NULL);
    if (!text) return;
    if (emit) {
        text->next = s->batch_text;
        s->batch_text = text;
    } else db_free(s->db, text);
}

/* ORDER BY the primary key, ascending, with a full top-N set whose last
 * key precedes next_key: no later row in key order can enter the set. */
int db_top_n_settled(db_stmt_t *s, const db_value_t *next_key)
{
    const db_value_t *worst;
    db_order_t *order;
    if (s->key_order_plan <= 0 || !s->keep || !s->candidate || ds_min_max_heap_size(&s->best) != s->keep)
        return 0;
    order = (db_order_t *)ds_vec_data(&s->order);
    worst = (const db_value_t *)ds_min_max_heap_peek_max(&s->best) + order->slot;
    return db_compare_values(worst, next_key) < 0;
}

void db_close_best(db_stmt_t *s)
{
    if (s->owns_heap_text)
        while (!ds_min_max_heap_is_empty(&s->best)) pop_best(s, 1, 0);
    ds_min_max_heap_destroy(&s->best);
}

/* Retain a completed result tuple in the output operator. */
static db_status_t store_result(db_stmt_t *s, db_value_t *values)
{
    if (s->keep) {
        db_text_block_t *text;
        db_status_t status;
        text = NULL;
        s->sort_stats.method = DB_SORT_TOP_N;
        s->sort_stats.input_rows++;
        if (ds_min_max_heap_size(&s->best) == s->keep) {
            if (db_compare_order(values, ds_min_max_heap_peek_max(&s->best), s) >= 0) return DB_OK;
            pop_best(s, 1, 0);
        }
        if (s->owns_heap_text) {
            status = db_hold_text(s->db, values, s->result_width, &text);
            if (status != DB_OK) return status;
            memcpy((char *)values + s->results.elem_size, &text, sizeof(text));
        }
        if (ds_min_max_heap_push(&s->best, values) != DS_OK) {
            db_free(s->db, text);
            return db_alloc_error(s->db);
        }
    } else if (s->sorted_distinct || ds_vec_size(&s->order)) {
        return db_sort_append(s, values);
    } else if (s->candidate && ds_vec_push(&s->results, values) != DS_OK) {
        return db_alloc_error(s->db);
    }
    return DB_OK;
}

/* Phase two of a window query hands each completed output tuple here. */
static db_status_t filter_distinct(db_stmt_t *s, db_value_t *values);

db_status_t db_emit_window_row(db_stmt_t *s, db_value_t *values)
{
    db_status_t status;
    if (s->distinct && !s->sorted_distinct) {
        status = admit(s, &s->output_set, values);
        if (status != DB_ROW) return status == DB_DONE ? DB_OK : status;
    } else if (s->distinct_filtering) {
        status = filter_distinct(s, values);
        if (status != DB_ROW) return status == DB_DONE ? DB_OK : status;
    }
    return store_result(s, values);
}

static db_status_t append_result(db_stmt_t *s, const db_value_t *row)
{
    db_order_t *key;
    db_value_t *values;
    size_t i;
    db_status_t status;
    if (s->windowed) return db_window_add(s, row);
    values = s->candidate ? s->candidate : (db_value_t *)ds_vec_emplace(&s->results);
    if (!values) return db_alloc_error(s->db);
    if (s->values_query) status = db_eval_values_row(s, s->position, values);
    else status = project_list(s, row, values);
    if (status != DB_OK) return status;
    if ((s->transient_rows || s->has_ordered || db_hybrid_grouping(s)) && s->grouped && !s->keep &&
        !s->sorted_distinct && !ds_vec_size(&s->order)) {
        status = db_hold_text(s->db, values, s->result_width, &s->run_text);
        if (status != DB_OK) return status;
    }
    if (s->distinct && !s->sorted_distinct) {
        status = admit(s, &s->output_set, values);
        if (status != DB_ROW) return status == DB_DONE ? DB_OK : status;
    } else if (s->distinct_filtering) {
        status = filter_distinct(s, values);
        if (status != DB_ROW) return status == DB_DONE ? DB_OK : status;
    }
    for (i = 0; i < ds_vec_size(&s->order); i++) {
        key = (db_order_t *)ds_vec_at(&s->order, i);
        if (key->program) {
            status = db_eval(s, key->program, row, &values[key->slot]);
            if (status != DB_OK) return status;
        }
    }
    return store_result(s, values);
}

static unsigned long tuple_hash(const void *key, void *user)
{
    const db_value_t *cells;
    size_t width, i;
    unsigned long hash, value;
    cells = (const db_value_t *)key;
    width = *(const size_t *)user;
    hash = 0;
    for (i = 0; i < width; i++) {
        if (db_is_collection(cells[i].type)) value = db_collection_hash(&cells[i]);
        else if (db_is_string(cells[i].type))
            value = ds_hash_fnv1a32(cells[i].u.basic.text.data, db_text_key_size(&cells[i]));
        else if (db_is_temporal(cells[i].type)) {
            const db_temporal_t *t;
            t = &cells[i].u.temporal;
            value = ds_hash_combine32((unsigned long)t->day,(unsigned long)t->second);
            value = ds_hash_combine32(value,(unsigned long)t->microsecond);
            hash = ds_hash_combine32(hash,ds_hash_combine32(cells[i].type == DB_TIME ? DB_TIME : DB_TIMESTAMP,value));
            continue;
        } else if (db_is_numeric(cells[i].type) || db_is_interval(cells[i].type)) {
            value = db_numeric_hash(&cells[i]);
            hash = ds_hash_combine32(hash, ds_hash_combine32(DB_INTEGER,value));
            continue;
        } else value = cells[i].type == DB_NULL ? 0UL : (unsigned long)cells[i].u.basic.integer;
        hash = ds_hash_combine32(hash, ds_hash_combine32((unsigned long)cells[i].type, value));
    }
    return hash;
}

unsigned long db_tuple_hash(const db_value_t *cells, size_t width)
{
    return tuple_hash(cells, &width);
}

static int tuple_compare(const db_value_t *a, const db_value_t *b, size_t count)
{
    size_t i;
    int cmp;
    for (i = 0; i < count; i++) {
        cmp = db_compare_values(&a[i], &b[i]);
        if (cmp) return cmp;
    }
    return 0;
}

static bool tuple_equal(const void *a, const void *b, void *user)
{
    return tuple_compare((const db_value_t *)a, (const db_value_t *)b,
                         *(const size_t *)user) == 0;
}

db_status_t db_tuple_map(db_stmt_t *s, ds_swiss_map_t *map, size_t *width, size_t payload)
{
    return db_tuple_map_db(s->db, map, width, payload);
}

db_status_t db_tuple_map_db(db_t *db, ds_swiss_map_t *map, size_t *width, size_t payload)
{
    ds_swiss_map_config_t config;
    ds_swiss_map_config_init(&config);
    config.context = &db->context;
    config.hash = tuple_hash;
    config.equal = tuple_equal;
    config.user = width;
    config.key_size = *width * sizeof(db_value_t);
    config.value_size = payload;
    if (ds_swiss_map_init(map, &config, 0) != DS_OK) return db_alloc_error(db);
    return DB_OK;
}

/* The offset is relative to the value slot and survives DSA map rehashes. */
static db_average_t *average_state(const db_aggregate_t *agg, db_value_t *slot)
{
    return (db_average_t *)((unsigned char *)slot + agg->average_offset);
}

static void finish_averages(db_stmt_t *s, db_value_t *state)
{
    db_aggregate_t *agg;
    size_t i;
    if (!s->has_average) return;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (DB_AVERAGE_STATE(agg->kind)) {
            db_aggregate_result(agg->kind, average_state(agg, &state[i]), &state[i]);
            /* AVG of intervals averages their months or seconds. */
            if (agg->kind == AGG_AVG && agg->argument && db_is_interval(agg->argument->type))
                db_interval_average(s->db, agg->argument->type, &state[i]);
        }
    }
}

static void init_aggregates(db_stmt_t *s, db_value_t *state)
{
    size_t i;
    db_aggregate_t *agg;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        db_value_clear(&state[i]);
        if (DB_AVERAGE_STATE(agg->kind)) memset(average_state(agg, &state[i]), 0, sizeof(db_average_t));
        if (agg->kind == AGG_COUNT || agg->kind == AGG_COUNT_IF) state[i].type = DB_INTEGER;
    }
}

/* NULL input represents a rejected FILTER or a NULL argument. COUNT(*)
 * uses a non-NULL marker. All input text is borrowed under the read guard. */
/* The aggregate's argument for row; *included is 0 when FILTER drops it. */
static db_status_t aggregate_input(db_stmt_t *s, db_aggregate_t *agg,
                                   const db_value_t *row, db_value_t *value, int *included)
{
    db_status_t status;
    db_value_clear(value);
    *included = 0;
    if (agg->filter) {
        status = predicate(s, agg->filter, row);
        if (status == DB_DONE) return DB_OK;
        if (status != DB_ROW) return status;
    }
    *included = 1;
    if (agg->argument) return db_eval(s, agg->argument, row, value);
    value->type = DB_INTEGER;
    value->u.basic.integer = 1;
    return DB_OK;
}

static db_status_t aggregate_step(db_stmt_t *s, db_aggregate_t *agg,
                                   db_value_t *state, db_value_t value,
                                   db_value_t *keys)
{
    db_status_t status;
    if (value.type == DB_NULL) return DB_OK;
    if (agg->distinct && s->group_input != DB_GROUP_SINGLE_ROW) {
        if (s->sort_memory) return db_distinct_add(s, agg, &value);
        keys[ds_vec_size(&s->groups)] = value;
        status = admit(s, agg->seen, keys);
        if (status == DB_DONE) return DB_OK;
        if (status != DB_ROW) return status;
    }
    return db_fold_value(s, agg, state, value);
}

db_status_t db_fold_value(db_stmt_t *s, db_aggregate_t *agg, db_value_t *state, db_value_t value)
{
    db_value_t sum;
    db_status_t status;
    int cmp;
    if (agg->kind == AGG_AVG)
        return db_average_add(s->db, average_state(agg, state), &value, agg->distinct);
    if (DB_PAIR_AGGREGATE(agg->kind))
        return db_covariance_add(s->db, average_state(agg, state), &value);
    if (DB_AVERAGE_STATE(agg->kind))
        return db_variance_add(s->db, average_state(agg, state), &value);
    if (agg->kind == AGG_COUNT || agg->kind == AGG_COUNT_IF) {
        if (agg->kind == AGG_COUNT_IF && !value.u.basic.integer) return DB_OK;
        if (state->u.basic.integer == DB_INTEGER_MAX)
            return db_fail(s->db, DB_RANGE, 0, "COUNT exceeds INTEGER range");
        state->u.basic.integer++;
    } else if ((s->group_cursor || s->hashing_groups || (s->transient_rows && !s->hash_view)) &&
               db_is_string(value.type)) {
        char *copy;
        cmp = db_compare_values(&value, state);
        if (state->type == DB_NULL || (agg->kind == AGG_MIN ? cmp < 0 : cmp > 0)) {
            copy = db_copy(s->db, value.u.basic.text.data, value.u.basic.text.size);
            if (!copy) return db_alloc_error(s->db);
            db_value_release(s->db, state);
            *state = value;
            state->u.basic.text.data = copy;
        }
    } else if (state->type == DB_NULL) *state = value;
    else if (agg->kind >= AGG_BIT_AND && agg->kind <= AGG_BIT_XOR) {
        db_op_t op;
        op = agg->kind == AGG_BIT_AND ? OP_BITAND : agg->kind == AGG_BIT_OR ? OP_BITOR : OP_BITXOR;
        db_bitwise(op, state, &value, state);
    } else if (agg->kind == AGG_SUM) {
        status = db_apply(s->db, OP_ADD, state, &value, 0, &sum);
        if (status != DB_OK) return status;
        *state = sum;
    } else {
        cmp = db_compare_values(&value, state);
        if (((agg->kind == AGG_MIN || agg->kind == AGG_EVERY) && cmp < 0) ||
            ((agg->kind == AGG_MAX || agg->kind == AGG_BOOL_OR) && cmp > 0))
            *state = value;
    }
    return DB_OK;
}

static db_status_t accumulate(db_stmt_t *s, db_value_t *state, const db_value_t *row,
                              db_value_t *keys)
{
    size_t i;
    db_aggregate_t *agg;
    db_value_t value;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        int included;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        status = aggregate_input(s, agg, row, &value, &included);
        if (status == DB_OK && agg->ordered) {
            db_value_t inputs[DB_MAX_COLUMNS + 1];
            if (value.type != DB_NULL || (included && agg->kind == AGG_ARRAY_AGG)) {
                status = db_ordered_inputs(s, agg, row, inputs);
                if (status == DB_OK) status = db_ordered_add(s, agg, &value, inputs);
            }
        } else if (status == DB_OK) status = aggregate_step(s, agg, &state[i], value, keys);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t finish_group(db_stmt_t *s, const db_value_t *row, db_value_t *state)
{
    db_status_t status;
    finish_averages(s, state);
    s->aggregate_values = state;
    status = predicate(s, s->having_predicate, row);
    if (status == DB_ROW) status = append_result(s, row);
    else if (status == DB_DONE) status = DB_OK;
    s->aggregate_values = NULL;
    return status;
}

static int table_edge_id(db_table_t *table, int last, unsigned long *id)
{
    size_t i, n;
    db_row_slot_t *slot;
    if (table->disk) return db_disk_edge_id(table, last, id);
    n = ds_vec_size(&table->rows);
    *id = 0;
    if (table->holes == n) return 1;
    for (i = 0; i < n; i++) {
        slot = db_slot(table, last ? n-1-i : i);
        if (slot->row) { *id = slot->id; break; }
    }
    return 1;
}

/* Return DB_DONE when an expression requires the regular aggregate path. */
static db_status_t metadata_group(db_stmt_t *s, db_value_t *state)
{
    size_t i, count, value;
    db_aggregate_t *agg;
    db_instruction_t *ins;
    db_column_t *column;
    unsigned long id;
    int last, have_edge[2];
    db_value_t edge[2];
    db_status_t status;
    have_edge[0] = have_edge[1] = 0;
    if (s->probe_exact) count = s->probe_count;
    else count = s->table->disk ? db_disk_count(s->table) :
                 ds_vec_size(&s->table->rows) - s->table->holes;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (agg->filter) return DB_DONE;
        ins = NULL;
        if (agg->argument) {
            if (ds_vec_size(&agg->argument->code) != 1) return DB_DONE;
            ins = (db_instruction_t *)ds_vec_data(&agg->argument->code);
        }
        if (agg->kind == AGG_COUNT) {
            value = count;
            if (ins && ins->op == OP_LITERAL) {
                if (ins->value.type == DB_NULL) value = 0;
                else if (agg->distinct && count) value = 1;
            } else if (ins && ins->op == OP_COLUMN) {
                column = (db_column_t *)ds_vec_at(&s->table->columns, ins->index);
                if (!column->primary && (!column->not_null || agg->distinct)) return DB_DONE;
            } else if (ins && ins->op != OP_ROW_ID) return DB_DONE;
            if (value > DB_INTEGER_MAX) return db_fail(s->db, DB_RANGE, 0, "COUNT exceeds INTEGER range");
            state[i].u.basic.integer = (long)value;
        } else if ((agg->kind == AGG_MIN || agg->kind == AGG_MAX) &&
                   ins && ins->op == OP_ROW_ID) {
            if (s->probe_exact)
                id = count ? db_slot(s->table, s->probe_slots[agg->kind == AGG_MAX ? count-1 : 0])->id : 0;
            else if (!table_edge_id(s->table, agg->kind == AGG_MAX, &id)) return DB_DONE;
            state[i] = db_row_id_value(id);
        } else if ((agg->kind == AGG_MIN || agg->kind == AGG_MAX) && s->table->disk &&
                   ins && ins->op == OP_COLUMN && ins->index == s->table->primary) {
            last = agg->kind == AGG_MAX;
            if (!have_edge[last]) {
                status = db_disk_key_extreme(s, last, &edge[last]);
                if (status != DB_OK) return status;
                have_edge[last] = 1;
            }
            state[i] = edge[last];
        } else return DB_DONE;
    }
    return DB_OK;
}

static db_status_t global_group(db_stmt_t *s)
{
    const db_value_t *row;
    db_value_t *state, keys[DB_MAX_COLUMNS + 1];
    db_status_t status;
    state = (db_value_t *)db_calloc(s->db, 1, s->aggregate_state_bytes);
    if (!state) return db_alloc_error(s->db);
    init_aggregates(s, state);
    if (!s->series && s->table && (!s->predicate || s->probe_exact) && !ds_vec_size(&s->joins)) {
        status = metadata_group(s, state);
        if (status != DB_DONE) {
            if (status == DB_OK) status = finish_group(s, s->null_keys, state);
            db_free(s->db, state);
            return status;
        }
        init_aggregates(s, state);
    }
    /* One INTEGER aggregate over one table reads the candidate rows
     * directly: resident slots as left_next chooses them, or page rows; a
     * WHERE runs through db_test as it would in source_next. */
    if (!s->series && s->table && !ds_vec_size(&s->joins) && ds_vec_size(&s->aggregates) == 1 &&
        !(s->table->disk && s->count_blocks)) {
        db_aggregate_t *agg;
        db_instruction_t *ins;
        agg = (db_aggregate_t *)ds_vec_data(&s->aggregates);
        ins = agg->argument && ds_vec_size(&agg->argument->code) == 1 ?
              (db_instruction_t *)ds_vec_data(&agg->argument->code) : NULL;
        if (!agg->filter && !agg->distinct &&
            (ins ? ins->op == OP_COLUMN && ins->result_type == DB_INTEGER &&
                   (agg->kind == AGG_SUM || agg->kind == AGG_MIN || agg->kind == AGG_MAX ||
                    agg->kind == AGG_COUNT)
                 : !agg->argument && agg->kind == AGG_COUNT)) {
            db_row_slot_t *slots;
            db_table_t *input;
            size_t i, first, total, pos;
            long sum, v;
            int present, probed, paged;
            /* An automatic index over a paged table addresses its copy. */
            input = s->left_copy && s->range_active ? s->left_copy : s->table;
            paged = input->disk != NULL;
            slots = (db_row_slot_t *)ds_vec_data(&input->rows);
            first = 0;
            total = paged ? DB_NONE : ds_vec_size(&input->rows);
            probed = s->probe_list || s->range_active;
            if (paged) ;
            else if (probed) total = s->probe_count;
            else if (s->lookup) total = s->point_row == DB_NONE ? 0 : 1;
            else if (s->lower_id || s->upper_id) {
                first = s->scan_first;
                total = s->scan_end - first;
            }
            sum = 0;
            present = agg->kind == AGG_COUNT;
            status = DB_OK;
            for (pos = 0; pos < total; pos++) {
                if (paged) {
                    status = db_disk_next(s, &row);
                    if (status != DB_ROW) {
                        if (status == DB_DONE) status = DB_OK;
                        break;
                    }
                    status = DB_OK;
                } else {
                    if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
                    i = probed ? s->probe_slots[pos] : s->lookup ? s->point_row : first + pos;
                    row = slots[i].row;
                    if (!row) continue;
                    s->left_id = slots[i].id;
                }
                if (s->predicate && !s->probe_exact) {
                    status = db_test(s, s->predicate, row);
                    if (status == DB_DONE) { status = DB_OK; continue; }
                    if (status != DB_ROW) break;
                    status = DB_OK;
                }
                if (ins && row[ins->index].type == DB_NULL) continue;
                v = ins ? row[ins->index].u.basic.integer : 1;
                if (agg->kind == AGG_COUNT || agg->kind == AGG_SUM) {
                    if (agg->kind == AGG_COUNT) v = 1;
                    if ((v > 0 && sum > DB_INTEGER_MAX-v) ||
                        (v < 0 && sum < DB_INTEGER_MIN-v)) {
                        status = db_fail(s->db,DB_RANGE,0,"integer aggregate overflow");
                        break;
                    }
                    sum += v;
                } else if (!present || (agg->kind == AGG_MIN ? v < sum : v > sum)) sum = v;
                present = 1;
            }
            if (present) { state->type = DB_INTEGER; state->u.basic.integer = sum; }
            if (status == DB_OK) status = finish_group(s,s->null_keys,state);
            db_free(s->db,state);
            return status;
        }
    }
    /* DISTINCT aggregates append their value after the (NULL) group keys. */
    memset(keys, 0, (ds_vec_size(&s->groups) + 1) * sizeof(keys[0]));
    while ((status = source_next(s, &row)) == DB_ROW) {
        status = accumulate(s, state, row, keys);
        if (status != DB_OK) break;
    }
    if (status == DB_DONE) {
        status = db_distinct_finish(s, state);
        if (status == DB_OK) status = db_ordered_finish(s, state);
        if (status == DB_OK && s->covered_count) {
            size_t i;
            for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
                if (s->covered_count > (unsigned long)(DB_INTEGER_MAX - state[i].u.basic.integer)) {
                    status = db_fail(s->db, DB_RANGE, 0, "COUNT exceeds INTEGER range");
                    break;
                }
                state[i].u.basic.integer += (long)s->covered_count;
            }
        }
        if (status == DB_OK) status = finish_group(s, s->null_keys, state);
    }
    {
        size_t i;
        /* Ordered results are owned; the output holds its own copies. */
        for (i = 0; s->has_ordered && i < ds_vec_size(&s->aggregates); i++)
            if (((db_aggregate_t *)ds_vec_at(&s->aggregates, i))->ordered) db_value_release(s->db, &state[i]);
    }
    if (s->transient_rows && !s->hash_view) {
        size_t i;
        for (i = 0; i < ds_vec_size(&s->aggregates); i++) db_value_release(s->db, &state[i]);
    }
    db_free(s->db, state);
    return status;
}

static db_status_t group_value(db_stmt_t *s, const db_group_key_t *key, const db_value_t *row,
                               db_value_t *out)
{
    if (key->nulled) { db_value_clear(out); return DB_OK; }
    return db_eval(s, key->program, row, out);
}

static db_status_t hash_groups(db_stmt_t *s)
{
    ds_swiss_map_t map;
    size_t i, n, cursor;
    const db_value_t *row;
    db_group_key_t *groups;
    db_value_t cells[DB_MAX_COLUMNS + 1], *state;
    const void *stored_key;
    void *stored_value;
    db_status_t status;
    n = ds_vec_size(&s->groups);
    groups = (db_group_key_t *)ds_vec_data(&s->groups);
    status = db_tuple_map(s, &map, &n, s->aggregate_state_bytes);
    if (status != DB_OK) return status;
    while ((status = source_next(s, &row)) == DB_ROW) {
        for (i = 0; i < n; i++) {
            status = group_value(s, &groups[i], row, &cells[i]);
            if (status != DB_OK) break;
        }
        if (status != DB_OK) break;
        state = (db_value_t *)ds_swiss_map_get(&map, cells);
        if (!state) {
            state = (db_value_t *)ds_swiss_map_emplace(&map, cells, NULL);
            if (!state) { status = db_alloc_error(s->db); break; }
            init_aggregates(s, state);
        }
        status = accumulate(s, state, row, cells);
        if (status != DB_OK) break;
    }
    if (status == DB_DONE) {
        status = DB_OK;
        cursor = 0;
        while (ds_swiss_map_next(&map, &cursor, &stored_key, &stored_value)) {
            status = finish_group(s, (const db_value_t *)stored_key, (db_value_t *)stored_value);
            if (status != DB_OK) break;
        }
    }
    ds_swiss_map_destroy(&map);
    return status;
}

/* The lookahead lasts until the next sort read. Keys and TEXT extrema
 * have separate ownership for the duration of a group. */
typedef struct db_group_cursor {
    db_stmt_t sort;
    db_value_t *state, *keys;
    const db_value_t *pending;
    db_text_block_t *key_text;
} db_group_cursor_t;

static db_status_t open_aggregate_sets(db_stmt_t *s)
{
    size_t i;
    db_aggregate_t *agg;
    db_status_t status;
    if (s->sort_memory || s->group_input) return DB_OK;
    s->aggregate_key_width = ds_vec_size(&s->groups) + 1;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (!agg->distinct) continue;
        agg->seen = (ds_swiss_map_t *)db_calloc(s->db, 1, sizeof(*agg->seen));
        if (!agg->seen) return db_alloc_error(s->db);
        status = db_tuple_map(s, agg->seen, &s->aggregate_key_width, 0);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static void clear_group_values(db_stmt_t *s, db_group_cursor_t *g)
{
    size_t i;
    db_free_text(s->db, &g->key_text);
    if (g->state)
        for (i = 0; i < ds_vec_size(&s->aggregates); i++)
            db_value_release(s->db, &g->state[i]);
}

static void hybrid_close(db_stmt_t *s);

void db_close_groups(db_stmt_t *s)
{
    size_t i;
    db_group_cursor_t *g;
    db_aggregate_t *agg;
    s->aggregate_values = NULL;
    hybrid_close(s);
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        db_distinct_close(s, agg);
        db_ordered_close(s, agg);
        if (agg->seen) {
            ds_swiss_map_destroy(agg->seen);
            db_free(s->db, agg->seen);
            agg->seen = NULL;
        }
    }
    g = s->group_cursor;
    if (!g) return;
    clear_group_values(s, g);
    db_sort_close(&g->sort);
    ds_vec_destroy(&g->sort.results);
    ds_vec_destroy(&g->sort.order);
    db_free(s->db, g->sort.candidate);
    db_free(s->db, g->state);
    db_free(s->db, g->keys);
    db_free(s->db, g);
    s->group_cursor = NULL;
}

/* The group cursor; unless groups come in order, its sort of rows by key. */
static db_status_t open_group_sort(db_stmt_t *s)
{
    db_group_cursor_t *g;
    db_stmt_t *sort;
    db_order_t order;
    db_value_t *cells;
    size_t n, a, i;
    db_status_t status;
    g = (db_group_cursor_t *)db_calloc(s->db, 1, sizeof(*g));
    if (!g) return db_alloc_error(s->db);
    s->group_cursor = g;
    sort = &g->sort;
    n = ds_vec_size(&s->groups);
    a = ds_vec_size(&s->aggregates);
    sort->db = s->db;
    g->state = (db_value_t *)db_calloc(s->db, 1, s->aggregate_state_bytes);
    g->keys = (db_value_t *)db_calloc(s->db, n + 1, sizeof(*g->keys));
    if (!g->state || !g->keys) return db_alloc_error(s->db);
    if (s->group_input) return DB_OK;
    sort->sort_memory = s->sort_memory;
    sort->temp_directory = s->temp_directory;
    sort->result_width = n + a + s->ordered_width + 1;
    ds_vec_init(&sort->results, sort->result_width * sizeof(*cells), &s->db->context);
    ds_vec_init(&sort->order, sizeof(order), &s->db->context);
    cells = (db_value_t *)db_calloc(s->db, sort->result_width, sizeof(*cells));
    sort->candidate = cells;
    status = cells ? DB_OK : db_alloc_error(s->db);
    memset(&order, 0, sizeof(order));
    order.nulls_first = 1;
    for (i = 0; status == DB_OK && i <= n; i++) {
        order.slot = i == n ? n + a + s->ordered_width : i;
        if (ds_vec_push(&sort->order, &order) != DS_OK) status = db_alloc_error(s->db);
    }
    return status;
}

/* Append a source row's keys (given, or computed when keys is NULL) and
 * aggregate inputs to the group sort. */
static db_status_t group_record(db_stmt_t *s, const db_value_t *row, const db_value_t *keys, size_t *ordinal)
{
    db_group_cursor_t *g;
    db_group_key_t *group;
    db_aggregate_t *agg;
    db_value_t *cells;
    size_t n, a, i;
    db_status_t status;
    g = s->group_cursor;
    cells = g->sort.candidate;
    n = ds_vec_size(&s->groups);
    a = ds_vec_size(&s->aggregates);
    status = DB_OK;
    if (keys) memcpy(cells, keys, n * sizeof(*cells));
    for (i = 0; !keys && i < n && status == DB_OK; i++) {
        group = (db_group_key_t *)ds_vec_at(&s->groups, i);
        status = group_value(s, group, row, &cells[i]);
    }
    for (i = 0; i < a && status == DB_OK; i++) {
        int included;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        status = aggregate_input(s, agg, row, &cells[n+i], &included);
        if (status != DB_OK || !agg->ordered) continue;
        /* Ordered aggregates also record their sort keys and extra input. */
        if (cells[n+i].type != DB_NULL || (included && agg->kind == AGG_ARRAY_AGG))
            status = db_ordered_inputs(s, agg, row, &cells[n + a + agg->ordered->extra_offset]);
        else {
            size_t k;
            for (k = 0; k <= agg->ordered->count; k++)
                db_value_clear(&cells[n + a + agg->ordered->extra_offset + k]);
        }
    }
    if (status != DB_OK) return status;
    if (*ordinal > (size_t)LONG_MAX) return db_fail(s->db, DB_LIMIT, 0, "group input ordinal exceeds host range");
    cells[n + a + s->ordered_width].type = DB_INTEGER;
    cells[n + a + s->ordered_width].u.basic.integer = (long)(*ordinal)++;
    return db_sort_append(&g->sort, cells);
}

static db_status_t open_groups(db_stmt_t *s)
{
    const db_value_t *row;
    size_t ordinal;
    db_status_t status;
    status = open_group_sort(s);
    if (status != DB_OK || s->group_input) return status;
    ordinal = 0;
    while (status == DB_OK && (status = source_next(s, &row)) == DB_ROW)
        status = group_record(s, row, NULL, &ordinal);
    if (status == DB_DONE) {
        db_drop_join_hashes(s);
        status = db_sort_finish(&s->group_cursor->sort);
    }
    s->group_sort_stats = s->group_cursor->sort.sort_stats;
    return status;
}

/* A pending source row stays valid until the next source read. Copy the
 * group's keys before advancing. The aggregate state owns TEXT extrema. */
static db_status_t fold_input_group(db_stmt_t *s, db_group_cursor_t *g)
{
    unsigned long id;
    size_t i, n;
    db_group_key_t *keys;
    db_status_t status;
    if (!g->pending) {
        status = source_next(s, &g->pending);
        if (status != DB_ROW) return status;
    }
    id = s->left_id;
    keys = (db_group_key_t *)ds_vec_data(&s->groups);
    n = ds_vec_size(&s->groups);
    for (i = 0; i < n; i++) {
        status = group_value(s, &keys[i], g->pending, &g->keys[i]);
        if (status != DB_OK) return status;
    }
    status = db_hold_text(s->db, g->keys, n, &g->key_text);
    if (status != DB_OK) return status;
    do {
        status = accumulate(s, g->state, g->pending, g->keys);
        if (status != DB_OK) return status;
        g->pending = NULL;
        if (s->group_input == DB_GROUP_SINGLE_ROW) break;
        status = source_next(s, &g->pending);
        if (status == DB_DONE) { g->pending = NULL; break; }
        if (status != DB_ROW) return status;
    } while (s->left_id == id);
    return DB_OK;
}

/* Return a completed group that passed HAVING. The next call reuses state. */
static db_status_t fold_sorted_group(db_stmt_t *s, db_group_cursor_t *g)
{
    db_aggregate_t *agg;
    size_t i, n;
    db_status_t status;
    n = ds_vec_size(&s->groups);
    if (!g->pending) {
        status = db_sort_next_record(&g->sort, &g->pending);
        if (status != DB_ROW) return status;
    }
    db_rewind_text(s);
    memcpy(g->keys, g->pending, n * sizeof(*g->keys));
    status = db_hold_text(s->db, g->keys, n, &g->key_text);
    if (status != DB_OK) return status;
    do {
        for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
            agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
            if (agg->ordered)
                status = db_ordered_add(s, agg, &g->pending[n+i],
                    &g->pending[n + ds_vec_size(&s->aggregates) + agg->ordered->extra_offset]);
            else status = aggregate_step(s, agg, &g->state[i], g->pending[n+i], g->keys);
            if (status != DB_OK) return status;
        }
        status = db_sort_next_record(&g->sort, &g->pending);
        if (status != DB_ROW && status != DB_DONE) return status;
    } while (g->pending && !tuple_compare(g->keys, g->pending, n));
    return DB_OK;
}

static db_status_t next_group(db_stmt_t *s)
{
    db_group_cursor_t *g;
    db_status_t status;
    g = s->group_cursor;
    for (;;) {
        clear_group_values(s, g);
        init_aggregates(s, g->state);
        status = s->group_input ? fold_input_group(s, g) : fold_sorted_group(s, g);
        if (status != DB_OK) return status;
        status = db_distinct_finish(s, g->state);
        if (status == DB_OK) status = db_ordered_finish(s, g->state);
        if (status != DB_OK) return status;
        finish_averages(s, g->state);
        s->aggregate_values = g->state;
        status = predicate(s, s->having_predicate, g->keys);
        if (status != DB_DONE) return status;
    }
}

/* Grouping by hashing within the sort memory budget: when a query needs
 * no per-group sort (ordered or DISTINCT aggregates) and its groups do not
 * arrive in order. */
int db_hybrid_grouping(const db_stmt_t *s)
{
    size_t i;
    if (!s->sort_memory || s->group_input || s->has_ordered || s->null_keys || !ds_vec_size(&s->groups))
        return 0;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++)
        if (((const db_aggregate_t *)ds_vec_at((ds_vec_t *)&s->aggregates, i))->distinct) return 0;
    return 1;
}

/* Hybrid hash aggregation. Groups enter a map while its estimated size
 * fits the sort memory budget; after that, rows of groups the map lacks go
 * to the group sort and fold there, as in sorted grouping. The map owns
 * its keys' text and its TEXT extrema until the statement closes its
 * groups; output copies what it keeps. */
static db_status_t hybrid_build(db_stmt_t *s)
{
    db_value_t cells[DB_MAX_COLUMNS + 1], *state;
    const db_value_t *row;
    db_group_key_t *groups;
    size_t i, n, used, entry, text, ordinal;
    db_status_t status;
    n = ds_vec_size(&s->groups);
    groups = (db_group_key_t *)ds_vec_data(&s->groups);
    s->hybrid_width = n;
    status = db_tuple_map(s, &s->hybrid_map, &s->hybrid_width, s->aggregate_state_bytes);
    if (status != DB_OK) return status;
    s->hybrid_phase = 1;
    s->hybrid_cursor = 0;
    /* A slot of a map at most half full, and its share of the control bytes. */
    entry = 2 * (n * sizeof(db_value_t) + s->aggregate_state_bytes + 1);
    used = ordinal = 0;
    s->hashing_groups = 1;
    while ((status = source_next(s, &row)) == DB_ROW) {
        for (i = 0; i < n; i++) {
            status = group_value(s, &groups[i], row, &cells[i]);
            if (status != DB_OK) break;
        }
        if (status != DB_OK) break;
        state = (db_value_t *)ds_swiss_map_get(&s->hybrid_map, cells);
        if (!state && !s->group_cursor) {
            for (i = 0, text = 0; i < n; i++)
                if (db_is_string(cells[i].type)) text += cells[i].u.basic.text.size + sizeof(db_text_block_t);
            if (used + entry + text > s->sort_memory) {
                status = open_group_sort(s);
                if (status != DB_OK) break;
            } else {
                status = db_hold_text(s->db, cells, n, &s->hybrid_text);
                if (status != DB_OK) break;
                state = (db_value_t *)ds_swiss_map_emplace(&s->hybrid_map, cells, NULL);
                if (!state) { status = db_alloc_error(s->db); break; }
                init_aggregates(s, state);
                used += entry + text;
            }
        }
        status = state ? accumulate(s, state, row, cells) : group_record(s, row, cells, &ordinal);
        if (status != DB_OK) break;
    }
    s->hashing_groups = 0;
    if (status != DB_DONE) return status;
    db_drop_join_hashes(s);
    if (!s->group_cursor) return DB_OK;
    status = db_sort_finish(&s->group_cursor->sort);
    s->group_sort_stats = s->group_cursor->sort.sort_stats;
    return status;
}

/* The next group that passes HAVING: the map's, then the sorted rest. */
static db_status_t hybrid_next(db_stmt_t *s, const db_value_t **keys)
{
    const void *stored_key;
    void *stored_value;
    db_status_t status;
    while (s->hybrid_phase == 1) {
        if (!ds_swiss_map_next(&s->hybrid_map, &s->hybrid_cursor, &stored_key, &stored_value)) {
            s->hybrid_phase = s->group_cursor ? 2 : 3;
            break;
        }
        finish_averages(s, (db_value_t *)stored_value);
        s->aggregate_values = (db_value_t *)stored_value;
        status = predicate(s, s->having_predicate, (const db_value_t *)stored_key);
        if (status == DB_ROW) { *keys = (const db_value_t *)stored_key; return DB_ROW; }
        if (status != DB_DONE) return status;
    }
    if (s->hybrid_phase != 2) return DB_DONE;
    status = next_group(s);
    if (status == DB_ROW) *keys = s->group_cursor->keys;
    else if (status == DB_DONE) s->hybrid_phase = 3;
    return status;
}

static void hybrid_close(db_stmt_t *s)
{
    const void *stored_key;
    void *stored_value;
    size_t cursor, i;
    if (!s->hybrid_phase) return;
    cursor = 0;
    while (ds_swiss_map_next(&s->hybrid_map, &cursor, &stored_key, &stored_value))
        for (i = 0; i < ds_vec_size(&s->aggregates); i++)
            db_value_release(s->db, &((db_value_t *)stored_value)[i]);
    ds_swiss_map_destroy(&s->hybrid_map);
    db_free_text(s->db, &s->hybrid_text);
    s->hybrid_phase = 0;
    s->hashing_groups = 0;
}

/* Grouped output that must be sorted or windowed: every group, in turn. */
static db_status_t hybrid_groups(db_stmt_t *s)
{
    const db_value_t *keys;
    db_status_t status;
    status = hybrid_build(s);
    while (status == DB_OK && (status = hybrid_next(s, &keys)) == DB_ROW)
        status = append_result(s, keys);
    return status == DB_DONE ? DB_OK : status;
}

static db_status_t aggregate_query(db_stmt_t *s)
{
    db_status_t status;
    status = open_aggregate_sets(s);
    if (status == DB_OK) {
        if (!ds_vec_size(&s->groups) || s->null_keys) status = global_group(s);
        else if (!s->sort_memory && !s->group_input && !s->has_ordered) status = hash_groups(s);
        else if (db_hybrid_grouping(s)) status = hybrid_groups(s);
        else {
            status = open_groups(s);
            while (status == DB_OK && (status = next_group(s)) == DB_ROW)
                status = append_result(s, s->group_cursor->keys);
            if (status == DB_DONE) status = DB_OK;
        }
    }
    db_close_groups(s);
    return status;
}

static int order_keys(const void *a, const void *b, db_stmt_t *s)
{
    db_order_t *order;
    size_t i, n;
    int cmp;
    const db_value_t *x, *y;
    order = (db_order_t *)ds_vec_data(&s->order);
    n = ds_vec_size(&s->order);
    for (i = 0; i < n; i++) {
        x = (const db_value_t *)a + order[i].slot;
        y = (const db_value_t *)b + order[i].slot;
        cmp = db_compare_values(x, y);
        if (cmp == 0) continue;
        if (x->type == DB_NULL || y->type == DB_NULL)
            return order[i].nulls_first ? cmp : -cmp;
        return order[i].descending ? -cmp : cmp;
    }
    return 0;
}

int db_compare_order(const void *a, const void *b, void *user)
{
    db_stmt_t *s;
    int cmp;
    s = (db_stmt_t *)user;
    cmp = order_keys(a, b, s);
    if (cmp) return cmp;
    /* Ordering keys form a prefix. A full projected-tuple tie breaker
     * makes equal DISTINCT results adjacent even for ORDER BY a subset. */
    return s->sorted_distinct ? tuple_compare((const db_value_t *)a,
        (const db_value_t *)b, s->result_width) : 0;
}

static db_status_t setup_output(db_stmt_t *s)
{
    size_t bytes;
    s->owns_heap_text = s->keep && (((s->sort_memory || s->group_input || s->has_ordered) &&
                                     ds_vec_size(&s->groups)) || s->transient_rows || s->values_query ||
                                    s->has_ordered);
    bytes = s->results.elem_size + (s->owns_heap_text ? sizeof(db_text_block_t *) : 0);
    s->candidate = (db_value_t *)db_alloc(s->db, bytes);
    if (!s->candidate) return db_alloc_error(s->db);
    if (s->keep)
        ds_min_max_heap_init(&s->best, bytes, db_compare_order, s, &s->db->context);
    /* DISTINCT queries have no hidden sort keys, so result_width is the key width. */
    if (s->distinct && !s->sorted_distinct) return db_tuple_map(s, &s->output_set, &s->result_width, 0);
    if (s->distinct && s->sorted_distinct && !s->distinct_filtering) {
        db_status_t status;
        status = db_tuple_map(s, &s->distinct_filter, &s->result_width, 0);
        if (status != DB_OK) return status;
        s->distinct_filtering = 1;
    }
    return DB_OK;
}

void db_close_distinct_filter(db_stmt_t *s)
{
    if (!s->distinct_filtering) return;
    ds_swiss_map_destroy(&s->distinct_filter);
    db_free_text(s->db, &s->distinct_text);
    s->distinct_bytes = 0;
    s->distinct_filtering = 0;
}

/* DB_DONE for a row the set has seen. While the set fits half the sort
 * memory, new rows enter it with their text; after that they pass to the
 * sort, which removes their repeats. Rows the set holds never reach the
 * sort twice, and rows it lacks never enter it later. */
static db_status_t filter_distinct(db_stmt_t *s, db_value_t *values)
{
    size_t i, entry, text;
    if (ds_swiss_map_get(&s->distinct_filter, values)) {
        /* Counted as the sort would count it. */
        s->sort_stats.input_rows++;
        s->sort_stats.duplicates_removed++;
        return DB_DONE;
    }
    if (s->distinct_filtering != 1) return DB_ROW;
    entry = 2 * (s->result_width * sizeof(db_value_t) + 1);
    for (i = 0, text = 0; i < s->result_width; i++)
        if (db_is_string(values[i].type)) text += values[i].u.basic.text.size + sizeof(db_text_block_t);
    if (s->distinct_bytes + entry + text > s->sort_memory / 2) {
        s->distinct_filtering = 2;
        return DB_ROW;
    }
    if (db_hold_text(s->db, values, s->result_width, &s->distinct_text) != DB_OK ||
        !ds_swiss_map_emplace(&s->distinct_filter, values, NULL))
        return db_alloc_error(s->db);
    s->distinct_bytes += entry + text;
    return DB_ROW;
}

/* A single sort column can reject rows before copying their projections.
 * Restrict projection pushdown to plain columns so evaluation errors in
 * computed expressions retain their original ordering. */
static size_t top_column(db_stmt_t *s)
{
    size_t i;
    db_order_t *order;
    db_program_t *program;
    db_instruction_t *ins;
    db_projection_t *projections;
    if (s->series || !s->keep || !s->table || s->table->disk || s->distinct || s->predicate || s->with_ties ||
        s->windowed || s->key_cursor || ds_vec_size(&s->joins) || ds_vec_size(&s->order) != 1) return DB_NONE;
    projections = (db_projection_t *)ds_vec_data(&s->projections);
    for (i=0; i<ds_vec_size(&s->projections); i++) {
        program = projections[i].program;
        ins = (db_instruction_t *)ds_vec_data(&program->code);
        if (ds_vec_size(&program->code) != 1 || ins->op != OP_COLUMN) return DB_NONE;
    }
    order = (db_order_t *)ds_vec_data(&s->order);
    program = order->program ? order->program : projections[order->slot].program;
    ins = (db_instruction_t *)ds_vec_data(&program->code);
    return ds_vec_size(&program->code)==1 && ins->op==OP_COLUMN ? ins->index : DB_NONE;
}

static db_status_t scan_top_column(db_stmt_t *s, size_t col)
{
    db_order_t *order;
    db_row_slot_t *slots;
    const db_value_t *limit, *v, *row;
    size_t i,n;
    int cmp;
    db_status_t status;
    slots = (db_row_slot_t *)ds_vec_data(&s->table->rows);
    n = ds_vec_size(&s->table->rows);
    order = (db_order_t *)ds_vec_data(&s->order);
    limit = NULL;
    for (i=0; i<n; i++) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        row = slots[i].row;
        if (!row) continue;
        v = row + col;
        if (limit) {
            if (v->type==DB_NULL || limit->type==DB_NULL) {
                cmp = (v->type!=DB_NULL) - (limit->type!=DB_NULL);
                if (!order->nulls_first) cmp = -cmp;
            } else {
                cmp = db_compare_values(v,limit);
                if (order->descending) cmp = -cmp;
            }
            if (cmp >= 0) { s->sort_stats.input_rows++; continue; }
        }
        status = append_result(s,row);
        if (status != DB_OK) return status;
        if (ds_min_max_heap_size(&s->best)==s->keep)
            limit = (const db_value_t *)ds_min_max_heap_peek_max(&s->best) + order->slot;
    }
    return DB_OK;
}

static db_status_t materialize(db_stmt_t *s)
{
    const db_value_t *row;
    db_status_t status;
    size_t skipped, col;
    int unsorted;
    if (s->values_query) {
        size_t count;
        count = ds_vec_size(&s->programs) / s->result_width;
        for (s->position = 0; s->position < count; s->position++) {
            if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
            db_rewind_text(s);
            status = append_result(s, NULL);
            if (status != DB_OK) return status;
        }
        status = DB_OK;
    } else if (s->grouped) status = aggregate_query(s);
    else if ((col = top_column(s)) != DB_NONE) status = scan_top_column(s,col);
    else {
        while ((status = source_next(s, &row)) == DB_ROW) {
            status = append_result(s, row);
            if (status != DB_OK) return status;
            /* Rows arrive in the order of the leading, unique sort key:
             * none after a full top-N set can enter it. */
            if (s->key_cursor && ds_min_max_heap_size(&s->best) == s->keep) break;
        }
        if (status == DB_DONE) status = DB_OK;
    }
    if (status == DB_OK && s->windowed) status = db_window_finish(s);
    if (status != DB_OK) return status;
    db_drop_join_hashes(s);
    if (s->distinct && !s->sorted_distinct) ds_swiss_map_destroy(&s->output_set);
    /* Rows the filter took whole are already distinct: unordered, unspilled
     * output needs no sort. */
    unsorted = s->distinct_filtering == 1 && !ds_vec_size(&s->order) && !s->spill;
    db_close_distinct_filter(s);
    if (s->keep) {
        for (skipped = 0; skipped < s->offset && !ds_min_max_heap_is_empty(&s->best); skipped++)
            pop_best(s, 0, 0);
    } else if (unsorted) {
        s->sort_stats.method = DB_SORT_MEMORY;
    } else if (s->sorted_distinct || ds_vec_size(&s->order)) {
        status = db_sort_finish(s);
        if (status != DB_OK) return status;
    }
    s->result_position = s->offset;
    s->materialized = 1;
    return DB_OK;
}

void db_store_vector_value(db_vector_t *vector, size_t pos, const db_value_t *value)
{
    ((unsigned char *)vector->valid)[pos] = value->type != DB_NULL;
    if (db_is_wide(value->type) || db_is_temporal(value->type) || value->type == DB_DOUBLE ||
        db_is_interval(value->type)) {
        db_text_t *text;
        text = (db_text_t *)&vector->texts[pos];
        text->size = db_is_interval(value->type) ? db_format_interval(value,(char *)text->data) :
                     db_is_temporal(value->type) ? db_format_temporal(value,(char *)text->data) :
                     value->type == DB_DOUBLE ? db_format_double(value->u.real,(char *)text->data) :
                                                   db_format_number(value,(char *)text->data);
    } else if (db_is_string(value->type)) ((db_text_t *)vector->texts)[pos] = value->u.basic.text;
    else if (value->type != DB_NULL) ((long *)vector->integers)[pos] = value->u.basic.integer;
}

/* Keep only the ORDER BY values at the FETCH boundary. Spilled TEXT
 * normally lives for one batch, while a peer group may span many batches. */
static db_status_t remember_tie(db_stmt_t *s, const db_value_t *row)
{
    db_order_t *key;
    db_value_t *cell;
    size_t i;
    s->tie_row = (db_value_t *)db_calloc(s->db, s->result_width, sizeof(*cell));
    if (!s->tie_row) return db_alloc_error(s->db);
    for (i = 0; i < ds_vec_size(&s->order); i++) {
        key = (db_order_t *)ds_vec_at(&s->order, i);
        cell = s->tie_row + key->slot;
        if (cell->type != DB_NULL) continue;
        *cell = row[key->slot];
        if (db_is_string(cell->type)) {
            cell->u.basic.text.data = db_copy(s->db, cell->u.basic.text.data, cell->u.basic.text.size);
            if (!cell->u.basic.text.data) return db_alloc_error(s->db);
        }
    }
    return DB_OK;
}

/* With no output sort or DISTINCT, publish each group directly to the
 * caller. OFFSET counts groups that pass HAVING, including across batches. */
static db_status_t hybrid_build(db_stmt_t *s);
static db_status_t hybrid_next(db_stmt_t *s, const db_value_t **keys);

/* Groups to the batch as hybrid grouping finds them. */
static db_status_t fetch_hybrid_groups(db_stmt_t *s)
{
    const db_value_t *keys;
    db_status_t status;
    db_value_t value;
    size_t i;
    if (!s->hybrid_phase) {
        status = hybrid_build(s);
        if (status != DB_OK) return status;
    }
    while (s->emitted < s->limit && s->batch.row_count < s->batch_capacity) {
        status = hybrid_next(s, &keys);
        if (status == DB_DONE) break;
        if (status != DB_ROW) return status;
        if (s->matched++ < s->offset) continue;
        for (i = 0; i < s->batch.column_count; i++) {
            status = project(s, i, keys, &value);
            if (status != DB_OK) return status;
            if (db_is_string(value.type)) {
                status = db_hold_text(s->db, &value, 1, &s->batch_text);
                if (status != DB_OK) return status;
            }
            db_store_vector_value(&s->vectors[i], s->batch.row_count, &value);
        }
        s->emitted++;
        s->batch.row_count++;
    }
    return s->batch.row_count ? DB_ROW : DB_DONE;
}

static db_status_t fetch_groups(db_stmt_t *s)
{
    db_status_t status;
    db_value_t value;
    size_t i;
    if (!s->group_cursor) {
        status = open_aggregate_sets(s);
        if (status == DB_OK) status = open_groups(s);
        if (status != DB_OK) return status;
    }
    while (s->emitted < s->limit && s->batch.row_count < s->batch_capacity) {
        status = next_group(s);
        if (status == DB_DONE) break;
        if (status != DB_ROW) return status;
        if (s->matched++ < s->offset) continue;
        for (i = 0; i < s->batch.column_count; i++) {
            status = project(s, i, s->group_cursor->keys, &value);
            if (status != DB_OK) return status;
            if (db_is_string(value.type)) {
                status = db_hold_text(s->db, &value, 1, &s->batch_text);
                if (status != DB_OK) return status;
            }
            db_store_vector_value(&s->vectors[i], s->batch.row_count, &value);
        }
        s->emitted++;
        s->batch.row_count++;
    }
    return s->batch.row_count ? DB_ROW : DB_DONE;
}

/* FETCH FIRST p PERCENT: the smallest count c with 100 c >= p * total,
 * in exact decimal arithmetic. */
static db_status_t percent_limit(db_stmt_t *s, size_t total)
{
    db_value_t p, n, product, hundred, mid_value, scaled;
    char text[64];
    size_t lo, hi, mid;
    db_status_t status;
    p = s->percent->op == OP_PARAM ?
        ((db_parameter_t *)ds_vec_at(&s->parameters, s->percent->index))->value : s->percent->value;
    if (p.type == DB_NULL || !db_is_numeric(p.type))
        return db_fail(s->db, DB_TYPE, s->percent->offset, "FETCH PERCENT requires a number");
    if (p.type == DB_DOUBLE) {
        db_format_double(p.u.real, text);
        status = db_parse_number(s->db, text, strlen(text), 0, DB_DECIMAL, s->percent->offset, &p);
        if (status != DB_OK) return status;
    }
    db_value_clear(&n);
    n.type = DB_INTEGER;
    if (db_numeric_compare(&p, &n) < 0)
        return db_fail(s->db, DB_RANGE, s->percent->offset, "FETCH PERCENT must not be negative");
    sprintf(text, "%lu", (unsigned long)total);
    status = db_parse_number(s->db, text, strlen(text), 0, DB_DECIMAL, s->percent->offset, &n);
    if (status == DB_OK) status = db_numeric_op(s->db, OP_MUL, &p, &n, s->percent->offset, &product);
    if (status == DB_OK) status = db_parse_number(s->db, "100", 3, 0, DB_DECIMAL, 0, &hundred);
    lo = 0;
    hi = total;
    while (status == DB_OK && lo < hi) {
        mid = lo + (hi - lo) / 2;
        sprintf(text, "%lu", (unsigned long)mid);
        status = db_parse_number(s->db, text, strlen(text), 0, DB_DECIMAL, 0, &mid_value);
        if (status == DB_OK) status = db_numeric_op(s->db, OP_MUL, &mid_value, &hundred, 0, &scaled);
        if (status != DB_OK) break;
        if (db_numeric_compare(&scaled, &product) >= 0) hi = mid;
        else lo = mid + 1;
    }
    if (status == DB_OK) s->limit = lo;
    return status;
}

db_status_t db_fetch_select(db_stmt_t *s)
{
    const db_value_t *row;
    db_value_t value;
    size_t i;
    db_status_t status;
    db_sort_release_batch(s);
    if (!s->limit || s->ties_done || (!s->with_ties && s->emitted >= s->limit)) return DB_DONE;
    if (s->existence_only && !s->grouped && !s->distinct && !s->values_query && !s->windowed) {
        /* Neither projection nor ordering affects whether a row survives
         * OFFSET. The private EXISTS consumer only checks DB_ROW. */
        do {
            status = source_next(s, &row);
            if (status != DB_ROW) return status;
        } while (s->matched++ < s->offset);
        s->batch.row_count = 1;
        return DB_ROW;
    }
    if ((s->sort_memory || s->group_input || s->has_ordered) && ds_vec_size(&s->groups) && !s->distinct &&
        !ds_vec_size(&s->order) && !s->windowed && !s->null_keys)
        return db_hybrid_grouping(s) ? fetch_hybrid_groups(s) : fetch_groups(s);
    if (!s->candidate && (s->distinct || ds_vec_size(&s->order) || s->windowed)) {
        status = setup_output(s);
        if (status != DB_OK) return status;
    }
    if (!s->materialized && (s->grouped || s->sorted_distinct || ds_vec_size(&s->order) || s->windowed)) {
        status = materialize(s);
        if (status != DB_OK) return status;
        if (s->percent) {
            status = percent_limit(s, s->sort_stats.input_rows - s->sort_stats.duplicates_removed);
            if (status != DB_OK) return status;
            if (!s->limit) return DB_DONE;
        }
    }
    while ((s->with_ties || s->emitted < s->limit) && s->batch.row_count < s->batch_capacity) {
        if (s->materialized) {
            if (s->keep) {
                if (ds_min_max_heap_is_empty(&s->best)) break;
                pop_best(s, 0, 1);
                row = s->candidate;
            } else if (s->spill) {
                status = db_sort_read(s);
                if (status == DB_DONE) break;
                if (status != DB_ROW) return status;
                row = s->candidate;
            } else {
                if (s->result_position >= ds_vec_size(&s->results)) break;
                row = (const db_value_t *)ds_vec_at(&s->results, s->result_position++);
            }
            if (s->tie_row && order_keys(row, s->tie_row, s)) { s->ties_done = 1; break; }
            if (s->with_ties && s->emitted == s->limit - 1) {
                status = remember_tie(s, row);
                if (status != DB_OK) return status;
            }
            for (i = 0; i < s->batch.column_count; i++)
                db_store_vector_value(&s->vectors[i], s->batch.row_count, &row[i]);
        } else {
            status = source_next(s, &row);
            if (status == DB_DONE) break;
            if (status != DB_ROW) return status;
            if (s->distinct) {
                status = project_list(s, row, s->candidate);
                if (status != DB_OK) return status;
                status = admit(s, &s->output_set, s->candidate);
                if (status == DB_DONE) continue;
                if (status != DB_ROW) return status;
            }
            if (s->matched++ < s->offset) continue;
            if (s->with_ties && s->id_order && s->emitted == s->limit - 1)
                s->limit_left_id = s->left_id;
            for (i = 0; i < s->batch.column_count; i++) {
                if (s->distinct) value = s->candidate[i];
                else {
                    status = project(s, i, row, &value);
                    if (status != DB_OK) return status;
                }
                if (s->transient_rows && db_is_string(value.type) && !s->hash_view) {
                    status = db_hold_text(s->db, &value, 1, &s->batch_text);
                    if (status != DB_OK) return status;
                }
                db_store_vector_value(&s->vectors[i], s->batch.row_count, &value);
            }
        }
        s->emitted++;
        s->batch.row_count++;
    }
    return s->batch.row_count ? DB_ROW : DB_DONE;
}
