#include "internal.h"

/* Column i's quoted strings with no type at and under node read as type,
 * as PostgreSQL resolves an unknown literal to the other input's type. */
static db_status_t coerce_arms(db_set_t *node, size_t i, int type)
{
    db_projection_t *p;
    db_status_t status;
    int coerced;
    if (node->op == SET_INPUT) {
        p = (db_projection_t *)ds_vec_at(&node->input->projections, i);
        if (node->input->values_query || !p->program || !db_program_untyped(p->program)) return DB_OK;
        coerced = db_coerce_untyped(node->input, p->program, type);
        if (coerced < 0) return node->input->db->error.code;
        node->types[i] = coerced ? type : DB_TEXT;
        return DB_OK;
    }
    status = coerce_arms(node->left, node->left_map ? node->left_map[i] : i, type);
    if (status == DB_OK) status = coerce_arms(node->right, node->right_map ? node->right_map[i] : i, type);
    return status;
}

/* Each binary operation compares its operands in their common type.
 * Widen again when a parent combines that result with another input. A
 * quoted string with no type takes the other input's type, text when
 * every input's is one. */
db_status_t db_set_types(db_stmt_t *s, db_set_t *node)
{
    size_t i;
    db_projection_t *p;
    db_status_t status;
    if (node->op == SET_INPUT) {
        for (i = 0; i < node->width; i++) {
            p = (db_projection_t *)ds_vec_at(&node->input->projections, i);
            node->types[i] = node->input->values_query ? p->values_type :
                             db_program_untyped(p->program) ? DB_UNKNOWN : p->program->type;
            node->collations[i] = (unsigned char)(node->input->values_query ? 0 : db_program_collation(p->program));
            node->smallints[i] = (unsigned char)db_result_small(node->input, i);
        }
        return DB_OK;
    }
    status = db_set_types(s, node->left);
    if (status != DB_OK) return status;
    status = db_set_types(s, node->right);
    if (status != DB_OK) return status;
    for (i = 0; i < node->width; i++) {
        node->collations[i] = node->left->collations[node->left_map ? node->left_map[i] : i];
        if (!node->collations[i]) node->collations[i] = node->right->collations[node->right_map ? node->right_map[i] : i];
        node->types[i] = node->left->types[node->left_map ? node->left_map[i] : i];
        if (!db_unify_types(&node->types[i], node->right->types[node->right_map ? node->right_map[i] : i]))
            return db_fail(s->db, DB_TYPE, 0, "incompatible set operation column types");
        if (node->types[i] != DB_UNKNOWN) {
            status = coerce_arms(node, i, node->types[i]);
            if (status != DB_OK) return status;
        } else if (node == s->compound) {
            node->types[i] = DB_TEXT;
            status = coerce_arms(node, i, DB_TEXT);
            if (status != DB_OK) return status;
        }
        /* SMALLINT when both operands' columns are, as PostgreSQL's. */
        node->smallints[i] = (unsigned char)db_small_meet(
            node->left->smallints[node->left_map ? node->left_map[i] : i],
            node->right->smallints[node->right_map ? node->right_map[i] : i]);
    }
    return DB_OK;
}

static void close_input(db_stmt_t *s, db_set_t *node)
{
    db_page_scan_stats_t pages;
    if (!node->opened) return;
    db_page_scan_stats(node->input, &pages);
    db_add_page_stats(&s->page_stats, &pages);
    db_reset_keep(node->input);
    node->opened = 0;
    node->batch = NULL;
}

void db_set_close(db_stmt_t *s, db_set_t *node)
{
    if (node->op == SET_INPUT) close_input(s, node);
    else {
        db_set_close(s, node->left);
        db_set_close(s, node->right);
    }
    if (node->map_ready) db_map_destroy(&node->counts);
    db_free_text(s->db, &node->text);
    node->map_ready = node->right_ready = node->finished = 0;
    node->position = 0;
}

static db_status_t input_next(db_stmt_t *s, db_set_t *node)
{
    size_t i, remaining;
    db_status_t status;
    /* A streaming window can stop partway through the next input batch.
     * Never enlarge the buffer during execution. Reset frees it on close. */
    if (!node->opened) node->input->batch_capacity = s->db->config.batch_rows;
    if (!s->distinct && !ds_vec_size(&s->order) && s->limit != DB_NONE &&
        s->matched >= s->offset && s->emitted < s->limit) {
        remaining = s->limit - s->emitted;
        if (remaining < node->input->batch_capacity) node->input->batch_capacity = remaining;
    }
    if (!node->opened) {
        status = db_correlate_arm(s, node->input);
        /* Its rows come back as values, not text read again. */
        if (status == DB_OK) status = db_raw_bits(node->input, DB_RAW_REALS | DB_RAW_VALUES);
        if (status == DB_OK) status = db_execute_at(node->input, &s->clock_value);
        if (status != DB_OK) return status;
        node->opened = 1;
    }
    if (!node->batch || node->position == node->batch->row_count) {
        status = db_next(node->input, &node->batch);
        if (status != DB_ROW) {
            close_input(s, node);
            return status;
        }
        node->position = 0;
    }
    for (i = 0; i < node->width; i++) {
        status = db_vector_cell(s->db, &node->batch->columns[i], node->position, s->set_row + i);
        if (status != DB_OK) return status;
    }
    node->position++;
    return DB_ROW;
}

/* The map copies the tuple. Retain text only when inserting a new key,
 * since the input batch can disappear on the next fetch. */
static db_status_t remember(db_stmt_t *s, db_set_t *node, size_t count)
{
    db_status_t status;
    status = db_hold_text(s->db, s->set_row, node->width, &node->text);
    if (status != DB_OK) return status;
    if (db_map_insert(&node->counts, s->set_row, &count) != DS_OK)
        return db_alloc_error(s->db);
    return DB_OK;
}

static db_status_t next_row(db_stmt_t *s, db_set_t *node);

static db_status_t operand(db_stmt_t *s, db_set_t *node, db_set_t *child)
{
    size_t i;
    const size_t *map;
    db_value_t moved[DB_MAX_COLUMNS];
    db_status_t status;
    if (child->finished) return DB_DONE;
    status = next_row(s, child);
    if (status == DB_DONE) child->finished = 1;
    if (status != DB_ROW) return status;
    map = child == node->left ? node->left_map : node->right_map;
    if (map) {
        for (i = 0; i < node->width; i++) moved[i] = s->set_row[map[i]];
        memcpy(s->set_row, moved, node->width * sizeof(*moved));
    }
    for (i = 0; i < node->width; i++) {
        status = db_widen_zoned(s->db, s->set_row + i, node->types[i], 0);
        if (status != DB_OK) return status;
        if (node->collations[i] && s->set_row[i].type == DB_TEXT)
            s->set_row[i].zone = (short)(DB_COLLATE_TAG | node->collations[i]);
    }
    return DB_ROW;
}

static db_status_t count_right(db_stmt_t *s, db_set_t *node)
{
    db_status_t status;
    size_t *count;
    while ((status = operand(s, node, node->right)) == DB_ROW) {
        count = (size_t *)db_map_get(&node->counts, s->set_row);
        if (!count) {
            status = remember(s, node, 1);
            if (status != DB_OK) return status;
        } else if (node->all) {
            if (*count == DB_NONE) return db_fail(s->db, DB_LIMIT, 0, "set multiplicity overflow");
            (*count)++;
        }
    }
    if (status != DB_DONE) return status;
    node->right_ready = 1;
    return DB_OK;
}

static db_status_t next_row(db_stmt_t *s, db_set_t *node)
{
    db_status_t status;
    size_t *count;
    if (node->op == SET_INPUT) return input_next(s, node);
    if (!node->map_ready && !(node->all && node->op == SET_UNION)) {
        status = db_tuple_map(s, &node->counts, &node->width, sizeof(size_t), DB_MAP_ROLE_DISTINCT);
        if (status != DB_OK) return status;
        node->map_ready = 1;
    }
    if (node->op != SET_UNION && !node->right_ready) {
        status = count_right(s, node);
        if (status != DB_OK) return status;
    }
    for (;;) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        status = operand(s, node, node->left);
        if (status == DB_DONE && node->op == SET_UNION)
            status = operand(s, node, node->right);
        if (status != DB_ROW) return status;
        if (node->op == SET_UNION && node->all) return DB_ROW;
        count = (size_t *)db_map_get(&node->counts, s->set_row);
        if (node->op == SET_INTERSECT) {
            if (!count || !*count) continue;
            (*count)--;
            return DB_ROW;
        }
        if (node->op == SET_EXCEPT && node->all) {
            if (!count || !*count) return DB_ROW;
            (*count)--;
            continue;
        }
        /* DISTINCT UNION remembers output keys. DISTINCT EXCEPT starts
         * with all right keys already excluded and remembers each output. */
        if (count) continue;
        status = remember(s, node, 1);
        return status == DB_OK ? DB_ROW : status;
    }
}

db_status_t db_set_next(db_stmt_t *s, const db_value_t **row)
{
    db_status_t status;
    if (s->compound->finished) return DB_DONE;
    *row = s->set_row;
    status = next_row(s, s->compound);
    if (status == DB_DONE) s->compound->finished = 1;
    return status;
}
