#include "internal.h"
#include "jsonb.h"
#include <dsa/algorithms/sort.h>
#include <dsa/structures/monotonic_queue.h>
#include <stddef.h>

/* Window functions run in two phases. Phase one evaluates every operand that
 * reads the input row (or the group tuple) into one buffered tuple per row.
 * Phase two sorts row positions once per distinct PARTITION BY/ORDER BY pair,
 * writes each call's result into its tuple slot, then evaluates QUALIFY and
 * the window-dependent output cells and hands the row to the usual DISTINCT,
 * ORDER BY and LIMIT operators. Buffered rows own their TEXT bytes. */

#define WINDOW_SLOT_LIMIT 1024
#define WINDOW_NESTING 64

static const struct {
    const char *name;
    db_window_fn_t fn;
    size_t lo, hi;
} functions[] = {
    { "row_number", WIN_ROW_NUMBER, 0, 0 }, { "rank", WIN_RANK, 0, 0 },
    { "dense_rank", WIN_DENSE_RANK, 0, 0 }, { "percent_rank", WIN_PERCENT_RANK, 0, 0 },
    { "cume_dist", WIN_CUME_DIST, 0, 0 }, { "ntile", WIN_NTILE, 1, 1 },
    { "lag", WIN_LAG, 1, 3 }, { "lead", WIN_LEAD, 1, 3 },
    { "first_value", WIN_FIRST_VALUE, 1, 1 }, { "last_value", WIN_LAST_VALUE, 1, 1 },
    { "nth_value", WIN_NTH_VALUE, 2, 2 }, { "locf", WIN_LOCF, 1, 1 }, { "interpolate", WIN_INTERPOLATE, 1, 2 }
};

int db_window_function(const char *name, db_window_fn_t *fn, size_t *lo, size_t *hi)
{
    size_t i;
    for (i = 0; i < sizeof(functions) / sizeof(functions[0]); i++) {
        if (strcmp(name, functions[i].name)) continue;
        *fn = functions[i].fn;
        *lo = functions[i].lo;
        *hi = functions[i].hi;
        return 1;
    }
    return 0;
}

static int has_window(const db_expr_t *expr, size_t depth)
{
    const db_expr_t *arg;
    if (!expr || depth > 4096) return 0;
    if (expr->op == OP_WINDOW || expr->op == OP_OUTPUT) return 1;
    for (arg = expr->left; arg; arg = arg->next)
        if (has_window(arg, depth + 1)) return 1;
    return has_window(expr->right, depth + 1);
}

int db_has_window(const db_expr_t *expr)
{
    return has_window(expr, 0);
}

static int ranking(db_window_fn_t fn)
{
    return fn == WIN_ROW_NUMBER || fn == WIN_RANK || fn == WIN_DENSE_RANK ||
           fn == WIN_PERCENT_RANK || fn == WIN_CUME_DIST || fn == WIN_NTILE ||
           fn == WIN_LAG || fn == WIN_LEAD || fn == WIN_LOCF || fn == WIN_INTERPOLATE;
}

/* Gap filling's positions: numbers, datetimes (as seconds) and intervals. */
static int position_type(int type)
{
    return db_is_numeric(type) || db_is_temporal(type) || db_is_any_interval(type) || type == DB_NULL ||
           type == DB_UNKNOWN;
}

static int counting_type(int type)
{
    return type == DB_INTEGER || type == DB_BIGINT || type == DB_NULL || type == DB_UNKNOWN;
}

/* ------------------------------------------------------------------ */
/* Binding                                                              */

static db_status_t new_slot(db_stmt_t *s, size_t offset, size_t *out)
{
    if (s->window_slots >= WINDOW_SLOT_LIMIT)
        return db_fail(s->db, DB_LIMIT, offset, "too many window operands");
    *out = s->window_slots++;
    return DB_OK;
}

/* Compile a window-free expression for phase one. Equal programs share a slot. */
static db_status_t window_input(db_stmt_t *s, db_expr_t *expr, size_t *slot,
                                db_program_t **program)
{
    db_window_input_t input, *other;
    size_t i;
    int saved;
    db_status_t status;
    saved = s->window_phase;
    s->window_phase = 0;
    status = db_program_new(s, expr, &input.program, !s->values_query, 0);
    s->window_phase = saved;
    if (status != DB_OK) return status;
    if (program) *program = input.program;
    for (i = 0; i < ds_vec_size(&s->window_inputs); i++) {
        other = (db_window_input_t *)ds_vec_at(&s->window_inputs, i);
        if (db_same_program(other->program, input.program)) {
            *slot = other->slot;
            return DB_OK;
        }
    }
    input.score_slot = DB_NONE;
    status = new_slot(s, expr->offset, &input.slot);
    if (status != DB_OK) return status;
    if (ds_vec_push(&s->window_inputs, &input) != DS_OK) return db_alloc_error(s->db);
    *slot = input.slot;
    return DB_OK;
}

/* Whether expr reads the operand of a CASE around it. */
static int free_case_value(const db_expr_t *expr, size_t depth)
{
    const db_expr_t *arg;
    if (!expr || depth > 4096) return 0;
    if (expr->op == OP_CASE_VALUE) return 1;
    if (expr->op == OP_EXTENDED_CASE) return free_case_value(expr->left, depth + 1);
    for (arg = expr->left; arg; arg = arg->next)
        if (free_case_value(arg, depth + 1)) return 1;
    return free_case_value(expr->right, depth + 1);
}

/* Mark each maximal window-free operand that reads row data. Constants and
 * parameters stay in the phase-two program, as do WHEN predicates on a
 * CASE operand. */
static db_status_t absorb(db_stmt_t *s, db_expr_t *expr, size_t depth)
{
    db_expr_t *arg;
    db_status_t status;
    size_t slot;
    if (depth >= s->db->config.max_expression_depth)
        return db_fail(s->db, DB_LIMIT, expr->offset, "expression tree depth limit exceeded");
    if (expr->op == OP_WINDOW || expr->op == OP_OUTPUT || expr->op == OP_CASE_VALUE) return DB_OK;
    if (!db_has_window(expr) && !free_case_value(expr, 0)) {
        if (expr->op == OP_LITERAL || expr->op == OP_PARAM || expr->op == OP_CLOCK ||
            expr->op == OP_OUTER || expr->op == OP_VARIABLE) return DB_OK;
        status = window_input(s, expr, &slot, NULL);
        if (status == DB_OK) expr->window_slot = slot + 1;
        return status;
    }
    for (arg = expr->left; arg; arg = arg->next) {
        status = absorb(s, arg, depth + 1);
        if (status != DB_OK) return status;
    }
    return expr->right ? absorb(s, expr->right, depth + 1) : DB_OK;
}

db_status_t db_window_program(db_stmt_t *s, db_expr_t *expr, db_program_t **out, int condition)
{
    db_status_t status;
    s->windowed = 1;
    status = absorb(s, expr, 0);
    if (status != DB_OK) return status;
    s->window_phase = 1;
    status = db_program_new(s, expr, out, 0, 0);
    s->window_phase = 0;
    if (status != DB_OK || !condition) return status;
    (*out)->condition = 1;
    if ((*out)->type != DB_BOOLEAN && (*out)->type != DB_NULL && (*out)->type != DB_UNKNOWN)
        return db_fail(s->db, DB_TYPE, expr->offset, "QUALIFY requires BOOLEAN");
    return DB_OK;
}

/* Copy a named window, optionally adding ORDER BY and a frame. */
static db_status_t resolve(db_stmt_t *s, const db_window_def_t *def, db_window_def_t *out,
                           size_t depth)
{
    db_window_def_t *named, base;
    db_status_t status;
    *out = *def;
    if (!def->base) return DB_OK;
    if (depth >= WINDOW_NESTING)
        return db_fail(s->db, DB_LIMIT, def->offset, "window definitions nest too deeply");
    for (named = s->window_defs; named && strcmp(named->name, def->base); named = named->next) {}
    if (!named) return db_fail(s->db, DB_NOT_FOUND, def->offset, "unknown window name");
    status = resolve(s, named, &base, depth + 1);
    if (status != DB_OK) return status;
    if (def->reference) {
        *out = base;
        out->offset = def->offset;
        out->base = NULL;
        return DB_OK;
    }
    if (def->partition)
        return db_fail(s->db, DB_SYNTAX, def->offset, "cannot override PARTITION BY of a named window");
    if (def->order && base.order)
        return db_fail(s->db, DB_SYNTAX, def->offset, "cannot override ORDER BY of a named window");
    if (base.mode != FRAME_DEFAULT)
        return db_fail(s->db, DB_SYNTAX, def->offset, "cannot copy a named window with a frame clause");
    out->partition = base.partition;
    if (!def->order) out->order = base.order;
    out->base = NULL;
    return DB_OK;
}

static db_status_t bind_sort(db_stmt_t *s, const db_window_def_t *def, size_t *out)
{
    size_t slots[2 * DB_MAX_COLUMNS];
    unsigned char descending[2 * DB_MAX_COLUMNS], nulls_first[2 * DB_MAX_COLUMNS];
    size_t keys, partitions = 0, i;
    const db_window_key_t *key;
    db_window_sort_t *sort;
    db_status_t status;
    keys = 0;
    for (i = 0; i < 2; i++) {
        for (key = i ? def->order : def->partition; key; key = key->next) {
            status = window_input(s, key->expr, &slots[keys], NULL);
            if (status != DB_OK) return status;
            descending[keys] = (unsigned char)key->descending;
            nulls_first[keys] = (unsigned char)key->nulls_first;
            keys++;
        }
        if (!i) partitions = keys;
    }
    *out = DB_NONE;
    if (!keys) return DB_OK;
    for (i = 0; i < ds_vec_size(&s->window_sorts); i++) {
        sort = *(db_window_sort_t **)ds_vec_at(&s->window_sorts, i);
        if (sort->keys == keys && sort->partitions == partitions &&
            !memcmp(sort->slots, slots, keys * sizeof(slots[0])) &&
            !memcmp(sort->descending, descending, keys) &&
            !memcmp(sort->nulls_first, nulls_first, keys)) {
            *out = i;
            return DB_OK;
        }
    }
    sort = (db_window_sort_t *)db_arena_alloc(s, sizeof(*sort));
    if (!sort) return db_alloc_error(s->db);
    sort->slots = (size_t *)db_arena_alloc(s, keys * sizeof(size_t));
    sort->descending = (unsigned char *)db_arena_alloc(s, keys);
    sort->nulls_first = (unsigned char *)db_arena_alloc(s, keys);
    if (!sort->slots || !sort->descending || !sort->nulls_first) return db_alloc_error(s->db);
    sort->keys = keys;
    sort->partitions = partitions;
    memcpy(sort->slots, slots, keys * sizeof(slots[0]));
    memcpy(sort->descending, descending, keys);
    memcpy(sort->nulls_first, nulls_first, keys);
    *out = ds_vec_size(&s->window_sorts);
    if (ds_vec_push(&s->window_sorts, &sort) != DS_OK) return db_alloc_error(s->db);
    return DB_OK;
}

/* Frame offsets are evaluated once per execution and cannot read rows. */
static db_status_t frame_offset(db_stmt_t *s, db_expr_t *expr, db_program_t **out)
{
    db_instruction_t *code;
    size_t i;
    db_status_t status;
    if (!expr) { *out = NULL; return DB_OK; }
    status = db_program_new(s, expr, out, 0, 0);
    if (status != DB_OK) return status;
    code = (db_instruction_t *)ds_vec_data(&(*out)->code);
    for (i = 0; i < ds_vec_size(&(*out)->code); i++) {
        if (code[i].op == OP_COLUMN || code[i].op == OP_ROW_ID || code[i].op == OP_SUBQUERY ||
            code[i].op == OP_AGG || code[i].op == OP_GROUP)
            return db_fail(s->db, DB_TYPE, code[i].offset, "frame offset must be a constant");
    }
    return DB_OK;
}

static db_status_t bind_frame(db_stmt_t *s, const db_window_def_t *def, db_window_t *w)
{
    db_status_t status;
    w->start_offset = w->end_offset = NULL;
    if (ranking(w->fn) || def->mode == FRAME_DEFAULT) {
        w->mode = FRAME_RANGE;
        w->start = BOUND_UNBOUNDED_PRECEDING;
        w->end = def->order ? BOUND_CURRENT_ROW : BOUND_UNBOUNDED_FOLLOWING;
        w->exclude = EXCLUDE_NO_OTHERS;
        return DB_OK;
    }
    w->mode = def->mode;
    w->start = def->start;
    w->end = def->end;
    w->exclude = def->exclude;
    if (w->mode == FRAME_RANGE && (def->start_offset || def->end_offset) &&
        (!def->order || def->order->next))
        return db_fail(s->db, DB_SYNTAX, def->offset,
                       "RANGE with an offset requires exactly one ORDER BY key");
    status = frame_offset(s, def->start_offset, &w->start_offset);
    if (status == DB_OK) status = frame_offset(s, def->end_offset, &w->end_offset);
    return status;
}

static int same_call(const db_window_t *a, const db_window_t *b)
{
    size_t i;
    if (a->fn != b->fn || a->aggregate != b->aggregate || a->arg_count != b->arg_count ||
        a->filter_slot != b->filter_slot || a->ignore_nulls != b->ignore_nulls || a->from_last != b->from_last ||
        a->sort != b->sort || a->mode != b->mode || a->start != b->start ||
        a->end != b->end || a->exclude != b->exclude ||
        !db_same_program(a->start_offset, b->start_offset) ||
        !db_same_program(a->end_offset, b->end_offset)) return 0;
    for (i = 0; i < a->arg_count; i++)
        if (a->arg_slot[i] != b->arg_slot[i]) return 0;
    return 1;
}

db_status_t db_bind_window(db_stmt_t *s, db_expr_t *expr)
{
    db_window_def_t def;
    db_window_t w, *call;
    db_expr_t *arg;
    size_t i, lo, hi;
    int saved;
    db_status_t status;
    if (expr->window_slot) return DB_OK;
    memset(&w, 0, sizeof(w));
    w.offset = expr->offset;
    w.filter_slot = DB_NONE;
    if (!db_window_function(expr->name, &w.fn, &lo, &hi)) {
        w.fn = WIN_AGGREGATE;
        w.aggregate = expr->aggregate;
    }
    w.ignore_nulls = expr->distinct;
    w.from_last = expr->from_last;
    if (w.ignore_nulls && w.fn != WIN_LAG && w.fn != WIN_LEAD && w.fn != WIN_FIRST_VALUE &&
        w.fn != WIN_LAST_VALUE && w.fn != WIN_NTH_VALUE)
        return db_fail(s->db, DB_SYNTAX, expr->offset, "IGNORE NULLS requires a value window function");
    status = resolve(s, expr->value.u.window_def, &def, 0);
    if (status != DB_OK) return status;
    saved = s->window_phase;
    s->window_phase = 0;
    for (arg = expr->left; arg && status == DB_OK; arg = arg->next) {
        if (w.arg_count == 3) {
            status = db_fail(s->db, DB_SYNTAX, arg->offset, "too many window function arguments");
            break;
        }
        status = window_input(s, arg, &w.arg_slot[w.arg_count], &w.args[w.arg_count]);
        /* jsonb_agg's and json_agg's composite values: their row type's names. */
        if (status == DB_OK && !w.arg_count && w.fn == WIN_AGGREGATE && DB_DOCUMENT_ARRAY_AGG(w.aggregate))
            w.shape = db_program_shape(s, w.args[0]);
        w.arg_count++;
    }
    if (status == DB_OK && expr->right)
        status = window_input(s, expr->right, &w.filter_slot, &w.filter);
    if (status == DB_OK) status = bind_sort(s, &def, &w.sort);
    if (status == DB_OK) status = bind_frame(s, &def, &w);
    s->window_phase = saved;
    if (status != DB_OK) return status;
    call = NULL;
    for (i = 0; i < ds_vec_size(&s->windows); i++) {
        call = *(db_window_t **)ds_vec_at(&s->windows, i);
        if (same_call(call, &w)) break;
    }
    if (i == ds_vec_size(&s->windows)) {
        status = new_slot(s, expr->offset, &w.slot);
        if (status != DB_OK) return status;
        call = (db_window_t *)db_arena_alloc(s, sizeof(*call));
        if (!call) return db_alloc_error(s->db);
        *call = w;
        if (ds_vec_push(&s->windows, &call) != DS_OK) return db_alloc_error(s->db);
    }
    expr->index = call->slot;
    expr->value.u.window = call;
    expr->window_slot = call->slot + 1;
    return DB_OK;
}

static void relocate(db_program_t *program, size_t base)
{
    db_instruction_t *code;
    size_t i;
    if (!program) return;
    code = (db_instruction_t *)ds_vec_data(&program->code);
    for (i = 0; i < ds_vec_size(&program->code); i++)
        if (code[i].op == OP_WINDOW || code[i].op == OP_SLOT) code[i].index += base;
}

/* These projection and hidden order keys have already been evaluated
 * when the window reads its inputs. Only reuse the same leaf distance,
 * including its exact parameter numbers. No evaluation crosses rows. */
static size_t earlier_score(db_stmt_t *s, db_program_t *program)
{
    size_t i;
    const db_projection_t *p;
    const db_order_t *key;
    if (s->grouped || s->compound || !db_leaf_distance(program)) return DB_NONE;
    for (i = 0; i < ds_vec_size(&s->projections); ++i) {
        p = (const db_projection_t *)ds_vec_at(&s->projections, i);
        if (!p->window && db_same_program(p->program, program)) return i;
    }
    for (i = 0; i < ds_vec_size(&s->order); ++i) {
        key = (const db_order_t *)ds_vec_at(&s->order, i);
        if (!key->window && key->program && db_same_program(key->program, program)) return key->slot;
    }
    return DB_NONE;
}

/* Window slots were numbered before hidden ORDER BY keys were known. */
db_status_t db_window_finish_binding(db_stmt_t *s)
{
    size_t i, j, base;
    db_window_t *w;
    db_window_sort_t *sort;
    db_window_input_t *input;
    db_projection_t *p;
    db_order_t *key;
    if (!s->windowed) return DB_OK;
    base = s->window_base = s->result_width;
    s->window_width = base + s->window_slots;
    for (i = 0; i < ds_vec_size(&s->window_inputs); i++) {
        input = (db_window_input_t *)ds_vec_at(&s->window_inputs, i);
        input->slot += base;
        input->score_slot = earlier_score(s, input->program);
    }
    for (i = 0; i < ds_vec_size(&s->windows); i++) {
        w = *(db_window_t **)ds_vec_at(&s->windows, i);
        w->slot += base;
        for (j = 0; j < w->arg_count; j++) w->arg_slot[j] += base;
        if (w->filter_slot != DB_NONE) w->filter_slot += base;
    }
    for (i = 0; i < ds_vec_size(&s->window_sorts); i++) {
        sort = *(db_window_sort_t **)ds_vec_at(&s->window_sorts, i);
        for (j = 0; j < sort->keys; j++) sort->slots[j] += base;
    }
    for (i = 0; i < ds_vec_size(&s->projections); i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (p->window) relocate(p->program, base);
    }
    for (i = 0; i < ds_vec_size(&s->order); i++) {
        key = (db_order_t *)ds_vec_at(&s->order, i);
        if (key->window) relocate(key->program, base);
    }
    relocate(s->qualify_predicate, base);
    ds_vec_init(&s->window_rows, s->window_width * sizeof(db_value_t), &s->db->context);
    return DB_OK;
}

size_t db_window_sort_count(const db_stmt_t *s)
{
    return ds_vec_size(&s->window_sorts);
}

db_status_t db_window_type(db_stmt_t *s, const db_instruction_t *ins, int *out)
{
    const db_window_t *w;
    int value;
    w = ins->value.u.window;
    value = w->arg_count ? w->args[0]->type : DB_INTEGER;
    if (w->filter && w->filter->type != DB_BOOLEAN && w->filter->type != DB_NULL &&
        w->filter->type != DB_UNKNOWN)
        return db_fail(s->db, DB_TYPE, w->offset, "FILTER requires BOOLEAN");
    switch (w->fn) {
    case WIN_ROW_NUMBER: case WIN_RANK: case WIN_DENSE_RANK:
        *out = DB_BIGINT;
        return DB_OK;
    case WIN_PERCENT_RANK: case WIN_CUME_DIST:
        *out = DB_DOUBLE;
        return DB_OK;
    case WIN_NTILE:
        if (!counting_type(value))
            return db_fail(s->db, DB_TYPE, w->offset, "NTILE requires INTEGER or BIGINT");
        *out = DB_BIGINT;
        return DB_OK;
    case WIN_LAG: case WIN_LEAD:
        if (w->arg_count > 1 && !counting_type(w->args[1]->type))
            return db_fail(s->db, DB_TYPE, w->offset, "window offset requires INTEGER or BIGINT");
        *out = value;
        if (w->arg_count > 2 && !db_unify_types(out, w->args[2]->type))
            return db_fail(s->db, DB_TYPE, w->offset, "default value type differs from the window value");
        return DB_OK;
    case WIN_NTH_VALUE:
        if (!counting_type(w->args[1]->type))
            return db_fail(s->db, DB_TYPE, w->offset, "NTH_VALUE position requires INTEGER or BIGINT");
        *out = value;
        return DB_OK;
    case WIN_FIRST_VALUE: case WIN_LAST_VALUE: case WIN_LOCF:
        *out = value;
        return DB_OK;
    case WIN_INTERPOLATE:
        if (!db_is_numeric(value) && value != DB_NULL && value != DB_UNKNOWN)
            return db_fail(s->db, DB_TYPE, w->offset, "INTERPOLATE requires a number");
        if (w->arg_count > 1 && !position_type(w->args[1]->type))
            return db_fail(s->db, DB_TYPE, w->offset, "INTERPOLATE's position is a number, a datetime or an interval");
        *out = DB_DOUBLE;
        return DB_OK;
    default:
        if (w->aggregate == AGG_LISTAGG && w->arg_count > 1 && w->args[1]->type != DB_TEXT &&
            w->args[1]->type != DB_NULL && w->args[1]->type != DB_UNKNOWN)
            return db_fail(s->db, DB_TYPE, w->offset, "LISTAGG separator must be character");
        return db_aggregate_type(s->db, w->aggregate, value, w->offset, out);
    }
}

/* ------------------------------------------------------------------ */
/* Phase one                                                            */

/* A column read directly, as db_eval reads one; anything else evaluated. */
static db_status_t window_value(db_stmt_t *s, const db_program_t *p, const db_value_t *row, db_value_t *out)
{
    const db_instruction_t *ins;
    ins = (const db_instruction_t *)DB_VDATA(&p->code);
    if (DB_VSIZE(&p->code) == 1 && ins->op == OP_COLUMN &&
        ((int)row[ins->index].type == ins->result_type || row[ins->index].type == DB_NULL)) {
        *out = row[ins->index];
        return DB_OK;
    }
    return db_eval(s, p, row, out);
}

db_status_t db_window_add(db_stmt_t *s, const db_value_t *row)
{
    db_value_t *tuple;
    db_projection_t *p;
    db_order_t *key;
    db_window_input_t *input;
    size_t i;
    db_status_t status;
    tuple = (db_value_t *)ds_vec_emplace(&s->window_rows);
    if (!tuple) return db_alloc_error(s->db);
    memset(tuple, 0, s->window_rows.elem_size);
    status = DB_OK;
    for (i = 0; i < ds_vec_size(&s->projections) && status == DB_OK; i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (!p->window) status = window_value(s, p->program, row, &tuple[i]);
    }
    for (i = 0; i < ds_vec_size(&s->order) && status == DB_OK; i++) {
        key = (db_order_t *)ds_vec_at(&s->order, i);
        if (key->program && !key->window) status = window_value(s, key->program, row, &tuple[key->slot]);
    }
    for (i = 0; i < ds_vec_size(&s->window_inputs) && status == DB_OK; i++) {
        input = (db_window_input_t *)ds_vec_at(&s->window_inputs, i);
        if (input->score_slot != DB_NONE && s->db->settings[DB_SETTING_HYBRID_SEARCH]) {
            tuple[input->slot] = tuple[input->score_slot];
            s->search_stats.score_reuses++;
        } else status = window_value(s, input->program, row, &tuple[input->slot]);
    }
    if (status == DB_OK)
        status = db_hold_text_bump(s->db, tuple, s->window_width, &s->window_text, &s->window_cursor,
                                   &s->window_room, NULL);
    if (status != DB_OK) ds_vec_pop(&s->window_rows, NULL);
    return status;
}

void db_window_close(db_stmt_t *s)
{
    db_free_text(s->db, &s->window_text);
    s->window_cursor = NULL;
    s->window_room = 0;
    ds_vec_destroy(&s->window_rows);
}

/* ------------------------------------------------------------------ */
/* Phase two                                                            */

typedef struct window_ctx {
    db_stmt_t *s;
    db_value_t *rows;
    size_t width;
    const db_window_sort_t *sort;
    const size_t *perm;            /* Current partition, in window order. */
    size_t m;                      /* Partition size. */
    const size_t *group_of;        /* Peer group of each partition position. */
    const size_t *group_start;     /* groups + 1 boundaries. */
    size_t groups;
    size_t *scratch;               /* m + 1 positions. */
} window_ctx_t;

#define CELL(c, position, slot) ((c)->rows[(c)->perm[position] * (c)->width + (slot)])

typedef struct frame {
    size_t lo[3], hi[3];
    size_t pieces;
} frame_t;

/* Offsets and the RANGE key segment for one call in one partition. */
typedef struct frame_info {
    unsigned long start_rows, end_rows;
    db_value_t start_value, end_value;
    size_t key_slot;
    int descending;
    size_t valued_lo, valued_hi;   /* Positions with a non-NULL RANGE key. */
} frame_info_t;

static int compare_keys(const db_value_t *rows, size_t width, const db_window_sort_t *sort,
                        size_t a, size_t b, size_t from, size_t to)
{
    const db_value_t *x, *y;
    size_t k;
    int cmp;
    for (k = from; k < to; k++) {
        x = &rows[a * width + sort->slots[k]];
        y = &rows[b * width + sort->slots[k]];
        cmp = db_compare_values(x, y);
        if (!cmp) continue;
        if (x->type == DB_NULL || y->type == DB_NULL) return sort->nulls_first[k] ? cmp : -cmp;
        return sort->descending[k] ? -cmp : cmp;
    }
    return 0;
}

static int compare_positions(const void *a, const void *b, void *user)
{
    const window_ctx_t *c;
    c = (const window_ctx_t *)user;
    return compare_keys(c->rows, c->width, c->sort, *(const size_t *)a, *(const size_t *)b,
                        0, c->sort->keys);
}

static db_value_t count_value(unsigned long n)
{
    db_value_t v;
    size_t i;
    db_value_clear(&v);
    v.type = DB_BIGINT;
    for (i = 0; n; i++) {
        v.u.num.pair[i] = (unsigned char)(n % 100UL);
        n /= 100UL;
    }
    return v;
}

/* Return zero for a negative value. Larger counts saturate. */
static int whole_count(const db_value_t *v, unsigned long *out)
{
    int i;
    unsigned long n;
    if (v->type == DB_INTEGER) {
        if (v->u.basic.integer < 0) return 0;
        *out = (unsigned long)v->u.basic.integer;
        return 1;
    }
    if (v->u.num.negative) return 0;
    n = 0;
    for (i = DB_PRECISION / 2 - 1; i >= 0; i--) {
        if (n > (ULONG_MAX - v->u.num.pair[i]) / 100UL) { *out = ULONG_MAX; return 1; }
        n = n * 100UL + v->u.num.pair[i];
    }
    *out = n;
    return 1;
}

static db_status_t offset_value(db_stmt_t *s, const db_window_t *w, db_program_t *program,
                                db_value_t *out)
{
    db_status_t status;
    if (!program) return DB_OK;
    status = db_eval(s, program, NULL, out);
    if (status != DB_OK) return status;
    if (out->type == DB_NULL)
        return db_fail(s->db, DB_RANGE, w->offset, "frame offset must not be NULL");
    if (w->mode == FRAME_RANGE) {
        db_value_t zero;
        if (!db_is_numeric(out->type) && !db_is_any_interval(out->type))
            return db_fail(s->db, DB_TYPE, w->offset, "RANGE offset must be numeric or an interval");
        db_value_clear(&zero);
        zero.type = DB_INTEGER;
        if (db_compare_values(out, &zero) < 0)
            return db_fail(s->db, DB_RANGE, w->offset, "frame offset must not be negative");
        return DB_OK;
    }
    if (out->type != DB_INTEGER && out->type != DB_BIGINT)
        return db_fail(s->db, DB_TYPE, w->offset, "frame offset requires INTEGER or BIGINT");
    return DB_OK;
}

static db_status_t prepare_frame(window_ctx_t *c, const db_window_t *w, frame_info_t *info)
{
    db_stmt_t *s;
    db_status_t status;
    size_t p;
    s = c->s;
    memset(info, 0, sizeof(*info));
    status = offset_value(s, w, w->start_offset, &info->start_value);
    if (status == DB_OK) status = offset_value(s, w, w->end_offset, &info->end_value);
    if (status != DB_OK) return status;
    if (w->mode != FRAME_RANGE) {
        if (w->start_offset && !whole_count(&info->start_value, &info->start_rows))
            return db_fail(s->db, DB_RANGE, w->offset, "frame offset must not be negative");
        if (w->end_offset && !whole_count(&info->end_value, &info->end_rows))
            return db_fail(s->db, DB_RANGE, w->offset, "frame offset must not be negative");
        return DB_OK;
    }
    if (!w->start_offset && !w->end_offset) return DB_OK;
    info->key_slot = c->sort->slots[c->sort->partitions];
    info->descending = c->sort->descending[c->sort->partitions];
    info->valued_lo = 0;
    info->valued_hi = c->m;
    if (c->sort->nulls_first[c->sort->partitions]) {
        for (p = 0; p < c->m && CELL(c, p, info->key_slot).type == DB_NULL; p++) {}
        info->valued_lo = p;
    } else {
        for (p = c->m; p && CELL(c, p - 1, info->key_slot).type == DB_NULL; p--) {}
        info->valued_hi = p;
    }
    if (info->valued_lo < info->valued_hi) {
        int type, intervals;
        type = CELL(c, info->valued_lo, info->key_slot).type;
        intervals = (w->start_offset && db_is_any_interval(info->start_value.type)) ||
                    (w->end_offset && db_is_any_interval(info->end_value.type));
        if (intervals) {
            /* Datetime keys take interval offsets (T614). */
            if ((w->start_offset && db_interval_arithmetic_type(OP_ADD, type, info->start_value.type) < 0) ||
                (w->end_offset && db_interval_arithmetic_type(OP_ADD, type, info->end_value.type) < 0))
                return db_fail(s->db, DB_TYPE, w->offset, "an interval RANGE offset needs a matching datetime key");
            return DB_OK;
        }
        if (!db_is_numeric(type) && type != DB_DATE)
            return db_fail(s->db, DB_TYPE, w->offset, "RANGE offset requires a numeric or DATE ordering key");
        if (type == DB_DATE && ((w->start_offset && info->start_value.type != DB_INTEGER) ||
                                (w->end_offset && info->end_value.type != DB_INTEGER)))
            return db_fail(s->db, DB_TYPE, w->offset, "DATE RANGE offsets count INTEGER days");
    }
    return DB_OK;
}

/* First position in the non-NULL key segment satisfying the bound. */
static db_status_t range_bound(window_ctx_t *c, const frame_info_t *info, size_t j,
                               const db_value_t *offset, int add, int end, size_t *out)
{
    db_value_t value, distance, target;
    const db_value_t *v;
    size_t lo, hi, mid;
    int cmp, satisfied, infinite, positive;
    db_status_t status;
    v = &CELL(c, j, info->key_slot);
    if (v->type == DB_NULL) {
        size_t g;
        g = c->group_of[j];
        *out = end ? c->group_start[g + 1] : c->group_start[g];
        return DB_OK;
    }
    value = *v;
    distance = *offset;
    /* INTEGER keys keep checked 32-bit arithmetic: a target outside that
     * range lies beyond every key, just like an infinite one. */
    if (db_is_any_interval(distance.type)) {
        /* Datetime keys move by intervals (SQL:2023 T614). */
        if (db_interval_arithmetic_type(OP_ADD, value.type, distance.type) < 0)
            return db_fail(c->s->db, DB_TYPE, 0, "an interval RANGE offset needs a matching datetime key");
    } else if (value.type == DB_DOUBLE || distance.type == DB_DOUBLE) {
        db_widen(&value, DB_DOUBLE);
        db_widen(&distance, DB_DOUBLE);
    } else if (value.type != DB_DATE && (value.type != DB_INTEGER || distance.type != DB_INTEGER)) {
        db_widen(&value, DB_DECIMAL);
        db_widen(&distance, DB_DECIMAL);
    }
    /* PRECEDING in descending order means larger keys. */
    positive = add != info->descending;
    status = db_apply(c->s->db, positive ? OP_ADD : OP_SUB, &value, &distance, 0, &target);
    infinite = status != DB_OK;
    if (infinite) {
        if (status != DB_RANGE) return status;
        db_clear_error(c->s->db);
    }
    lo = info->valued_lo;
    hi = info->valued_hi;
    if (infinite) {
        /* An overflowing target lies beyond every stored key. */
        satisfied = info->descending ? positive : !positive;
        *out = satisfied ? lo : hi;
        return DB_OK;
    }
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        cmp = db_compare_values(&CELL(c, mid, info->key_slot), &target);
        if (info->descending) cmp = -cmp;
        satisfied = end ? cmp > 0 : cmp >= 0;
        if (satisfied) hi = mid;
        else lo = mid + 1;
    }
    *out = lo;
    return DB_OK;
}

static db_status_t frame_of(window_ctx_t *c, const db_window_t *w, const frame_info_t *info,
                            size_t j, frame_t *f)
{
    size_t m, g, gs, ge, lo, hi, xlo, xhi;
    unsigned long k;
    db_status_t status;
    m = c->m;
    g = c->group_of[j];
    gs = c->group_start[g];
    ge = c->group_start[g + 1];
    lo = 0;
    hi = m;
    switch (w->start) {
    case BOUND_UNBOUNDED_PRECEDING: lo = 0; break;
    case BOUND_CURRENT_ROW: lo = w->mode == FRAME_ROWS ? j : gs; break;
    case BOUND_PRECEDING:
        k = info->start_rows;
        if (w->mode == FRAME_ROWS) lo = k <= j ? j - k : 0;
        else if (w->mode == FRAME_GROUPS) lo = k <= g ? c->group_start[g - k] : 0;
        else {
            status = range_bound(c, info, j, &info->start_value, 0, 0, &lo);
            if (status != DB_OK) return status;
        }
        break;
    default:
        k = info->start_rows;
        if (w->mode == FRAME_ROWS) lo = k < m - j ? j + k : m;
        else if (w->mode == FRAME_GROUPS) lo = k < c->groups - g ? c->group_start[g + k] : m;
        else {
            status = range_bound(c, info, j, &info->start_value, 1, 0, &lo);
            if (status != DB_OK) return status;
        }
        break;
    }
    switch (w->end) {
    case BOUND_UNBOUNDED_FOLLOWING: hi = m; break;
    case BOUND_CURRENT_ROW: hi = w->mode == FRAME_ROWS ? j + 1 : ge; break;
    case BOUND_PRECEDING:
        k = info->end_rows;
        if (w->mode == FRAME_ROWS) hi = k <= j ? j - k + 1 : 0;
        else if (w->mode == FRAME_GROUPS) hi = k <= g ? c->group_start[g - k + 1] : 0;
        else {
            status = range_bound(c, info, j, &info->end_value, 0, 1, &hi);
            if (status != DB_OK) return status;
        }
        break;
    default:
        k = info->end_rows;
        if (w->mode == FRAME_ROWS) hi = k < m - j ? j + k + 1 : m;
        else if (w->mode == FRAME_GROUPS) hi = k < c->groups - g ? c->group_start[g + k + 1] : m;
        else {
            status = range_bound(c, info, j, &info->end_value, 1, 1, &hi);
            if (status != DB_OK) return status;
        }
        break;
    }
    if (hi < lo) hi = lo;
    f->pieces = 0;
    xlo = xhi = 0;
    if (w->exclude == EXCLUDE_CURRENT_ROW) { xlo = j; xhi = j + 1; }
    else if (w->exclude != EXCLUDE_NO_OTHERS) { xlo = gs; xhi = ge; }
    if (xlo == xhi) {
        f->lo[0] = lo;
        f->hi[0] = hi;
        f->pieces = 1;
        return DB_OK;
    }
    if (lo < xlo) {
        f->lo[f->pieces] = lo;
        f->hi[f->pieces++] = hi < xlo ? hi : xlo;
    }
    if (w->exclude == EXCLUDE_TIES && lo <= j && j < hi) {
        f->lo[f->pieces] = j;
        f->hi[f->pieces++] = j + 1;
    }
    if (xhi < hi) {
        f->lo[f->pieces] = lo > xhi ? lo : xhi;
        f->hi[f->pieces++] = hi;
    }
    return DB_OK;
}

typedef struct window_state {
    db_value_t value;
    db_average_t average;
} window_state_t;

static void state_init(const db_window_t *w, window_state_t *st)
{
    memset(st, 0, sizeof(*st));
    if (w->aggregate == AGG_COUNT || w->aggregate == AGG_COUNT_IF) st->value.type = DB_INTEGER;
}

/* NULL stands for a rejected FILTER or a NULL argument. */
static db_value_t aggregate_input(const window_ctx_t *c, const db_window_t *w, size_t j)
{
    db_value_t v;
    const db_value_t *row;
    row = &c->rows[c->perm[j] * c->width];
    db_value_clear(&v);
    if (w->filter_slot != DB_NONE &&
        (row[w->filter_slot].type != DB_BOOLEAN || !row[w->filter_slot].u.basic.integer)) return v;
    if (w->arg_count) return row[w->arg_slot[0]];
    v.type = DB_INTEGER;
    v.u.basic.integer = 1;
    return v;
}

static db_status_t state_add(db_stmt_t *s, const db_window_t *w, db_aggregate_t *agg,
                             window_state_t *st, db_value_t v)
{
    int cmp;
    if (v.type == DB_NULL) return DB_OK;
    if (w->aggregate == AGG_MIN || w->aggregate == AGG_MAX) {
        if (st->value.type != DB_NULL) {
            cmp = db_compare_values(&v, &st->value);
            /* Of equal intervals the later, as PostgreSQL's. */
            if (w->aggregate == AGG_MIN ? cmp >= 0 : cmp <= 0) {
                if (cmp || v.type != DB_INTERVAL) return DB_OK;
            }
        }
        st->value = v;
        return DB_OK;
    }
    return db_fold_value(s, agg, &st->value, v);
}

static db_status_t state_result(db_t *db, const db_window_t *w, const window_state_t *st, db_value_t *out)
{
    db_status_t status;
    if (w->aggregate == AGG_AVG && st->value.type == DB_INTERVAL) {
        /* PostgreSQL's interval: the sum over the count. */
        (void)db_pgi_scale(db, &st->value, (double)st->average.count, 1, 0, out);
        return DB_OK;
    }
    if (DB_AVERAGE_STATE(w->aggregate)) {
        status = db_aggregate_result(db, w->aggregate, &st->average, out);
        if (status != DB_OK) return status;
        /* AVG of intervals averages their months or seconds. */
        if (w->aggregate == AGG_AVG && w->args[0] && db_is_interval(w->args[0]->type))
            db_interval_average(db, w->args[0]->type, out);
    } else *out = st->value;
    return DB_OK;
}

static db_status_t fold_range(window_ctx_t *c, const db_window_t *w, db_aggregate_t *agg,
                              window_state_t *st, size_t lo, size_t hi)
{
    db_status_t status;
    for (; lo < hi; lo++) {
        if (DB_INTERRUPTED(c->s->db)) return DB_CANCELLED;
        status = state_add(c->s, w, agg, st, aggregate_input(c, w, lo));
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* COUNT over any frame: prefix sums of contributing rows. */
static db_status_t count_partition(window_ctx_t *c, const db_window_t *w)
{
    frame_info_t info;
    frame_t f;
    size_t j, i, total, *prefix;
    db_value_t v;
    db_status_t status;
    prefix = c->scratch;
    prefix[0] = 0;
    for (j = 0; j < c->m; j++) {
        v = aggregate_input(c, w, j);
        prefix[j + 1] = prefix[j] + (v.type != DB_NULL &&
            (w->aggregate != AGG_COUNT_IF || v.u.basic.integer));
    }
    status = prepare_frame(c, w, &info);
    if (status != DB_OK) return status;
    for (j = 0; j < c->m; j++) {
        status = frame_of(c, w, &info, j, &f);
        if (status != DB_OK) return status;
        total = 0;
        for (i = 0; i < f.pieces; i++) total += prefix[f.hi[i]] - prefix[f.lo[i]];
        db_value_clear(&v);
        v.type = DB_INTEGER;
        status = db_count_add(c->s->db, &v, (long)total);
        if (status != DB_OK) return status;
        CELL(c, j, w->slot) = v;
    }
    return DB_OK;
}

typedef struct queue_ctx {
    const window_ctx_t *c;
    size_t slot;
    int largest;
} queue_ctx_t;

static int compare_queued(const void *a, const void *b, void *user)
{
    const queue_ctx_t *q;
    int cmp;
    q = (const queue_ctx_t *)user;
    cmp = db_compare_values(&CELL(q->c, *(const size_t *)a, q->slot),
                            &CELL(q->c, *(const size_t *)b, q->slot));
    return q->largest ? -cmp : cmp;
}

/* MIN and MAX over monotonically advancing frames with a DSA monotonic queue. */
static db_status_t extreme_partition(window_ctx_t *c, const db_window_t *w)
{
    ds_monotonic_queue_t queue;
    queue_ctx_t q;
    frame_info_t info;
    frame_t f;
    size_t j, pushed, first, count, *positions;
    unsigned long base, seq;
    const size_t *front;
    db_value_t v;
    db_status_t status;
    status = prepare_frame(c, w, &info);
    if (status != DB_OK) return status;
    q.c = c;
    q.slot = w->arg_slot[0];
    q.largest = w->aggregate == AGG_MAX;
    if (ds_monotonic_queue_init(&queue, sizeof(size_t), compare_queued, &q, &c->s->db->context) != DS_OK)
        return db_alloc_error(c->s->db);
    positions = c->scratch;
    base = ds_monotonic_queue_next_seq(&queue);
    pushed = first = count = 0;
    for (j = 0; j < c->m && status == DB_OK; j++) {
        if (DB_INTERRUPTED(c->s->db)) { status = DB_CANCELLED; break; }
        status = frame_of(c, w, &info, j, &f);
        if (status != DB_OK) break;
        if (pushed < f.lo[0]) pushed = f.lo[0];
        for (; pushed < f.hi[0]; pushed++) {
            v = aggregate_input(c, w, pushed);
            if (v.type == DB_NULL) continue;
            if (ds_monotonic_queue_push(&queue, &pushed, &seq) != DS_OK) {
                status = db_alloc_error(c->s->db);
                break;
            }
            positions[count++] = pushed;
        }
        if (status != DB_OK) break;
        while (first < count && positions[first] < f.lo[0]) first++;
        ds_monotonic_queue_expire_before(&queue, base + (unsigned long)first);
        front = (const size_t *)ds_monotonic_queue_front(&queue, NULL);
        if (front) CELL(c, j, w->slot) = CELL(c, *front, w->arg_slot[0]);
        else db_value_clear(&CELL(c, j, w->slot));
    }
    ds_monotonic_queue_destroy(&queue);
    return status;
}

/* LISTAGG (STRING_AGG), ARRAY_AGG, jsonb_agg and jsonb_object_agg over
 * each row's frame, in window order, built again for each row and held
 * with the buffered rows' text. A row a FILTER rejects never counts;
 * LISTAGG leaves NULL values out, ARRAY_AGG and jsonb_agg keep them. An
 * empty frame gives NULL. */
typedef struct frame_text {
    char *data;
    size_t size, capacity;
} frame_text_t;

static db_status_t frame_text_add(db_t *db, frame_text_t *b, const db_text_t *t)
{
    char *grown;
    size_t capacity;
    if (!t->size) return DB_OK;
    if (t->size > DB_NONE - b->size - 1) return db_fail(db, DB_LIMIT, 0, "LISTAGG result exceeds host range");
    if (b->size + t->size > b->capacity) {
        capacity = b->capacity ? b->capacity : 64;
        while (capacity < b->size + t->size)
            capacity = capacity > DB_NONE / 2 ? b->size + t->size : capacity * 2;
        grown = (char *)db_alloc(db, capacity);
        if (!grown) return db_alloc_error(db);
        if (b->size) memcpy(grown, b->data, b->size);
        db_free(db, b->data);
        b->data = grown;
        b->capacity = capacity;
    }
    memcpy(b->data + b->size, t->data, t->size);
    b->size += t->size;
    return DB_OK;
}

static db_status_t collect_frame(window_ctx_t *c, const db_window_t *w, const frame_t *f, int type,
                                 frame_text_t *text, db_value_t *out)
{
    db_collector_t collector;
    db_jsonb_builder_t builder;
    const db_value_t *row;
    size_t i, x, kept;
    db_status_t status;
    db_value_clear(out);
    text->size = 0;
    memset(&collector, 0, sizeof(collector));
    if (DB_DOCUMENT_AGG(w->aggregate)) {
        db_jsonb_builder_start(c->s->db, &builder, w->aggregate);
        builder.shape = w->shape;
        builder.verbatim = w->arg_count && w->args[0] && w->args[0]->small == DB_SMALL_PG + DB_PG_JSON;
    }
    kept = 0;
    status = DB_OK;
    for (i = 0; i < f->pieces && status == DB_OK; i++) {
        for (x = f->lo[i]; x < f->hi[i] && status == DB_OK; x++) {
            const db_value_t *value;
            row = &c->rows[c->perm[x] * c->width];
            if (w->filter_slot != DB_NONE &&
                (row[w->filter_slot].type != DB_BOOLEAN || !row[w->filter_slot].u.basic.integer)) continue;
            value = &row[w->arg_slot[0]];
            if (w->aggregate == AGG_LISTAGG) {
                const db_value_t *separator;
                if (value->type == DB_NULL) continue;
                separator = w->arg_count > 1 ? &row[w->arg_slot[1]] : NULL;
                if (kept && separator && separator->type == DB_TEXT)
                    status = frame_text_add(c->s->db, text, &separator->u.basic.text);
                if (status == DB_OK) status = frame_text_add(c->s->db, text, &value->u.basic.text);
            } else if (w->aggregate == AGG_ARRAY_AGG) {
                status = db_collector_add(c->s, &collector, db_element_type(type), value);
            } else db_jsonb_builder_add(&builder, value);
            kept++;
            if (DB_INTERRUPTED(c->s->db)) status = DB_CANCELLED;
        }
    }
    if (DB_DOCUMENT_AGG(w->aggregate)) {
        if (status != DB_OK || !kept) {
            db_jsonb_builder_drop(&builder);
            return status;
        }
        return db_jsonb_builder_finish(&builder, out);
    }
    if (w->aggregate == AGG_ARRAY_AGG) {
        if (status != DB_OK || !kept) {
            db_free(c->s->db, collector.data);
            return status;
        }
        return db_collector_finish(c->s->db, &collector, type, out);
    }
    if (status != DB_OK || !kept) return status;
    out->type = DB_TEXT;
    out->u.basic.text.data = text->size ? text->data : "";
    out->u.basic.text.size = text->size;
    return DB_OK;
}

static db_status_t collect_partition(window_ctx_t *c, const db_window_t *w)
{
    db_stmt_t *s;
    frame_info_t info;
    frame_t f;
    frame_text_t text;
    db_value_t result, held;
    size_t j;
    int type;
    db_status_t status;
    s = c->s;
    type = DB_TEXT;
    if (w->aggregate == AGG_ARRAY_AGG) {
        status = db_aggregate_type(s->db, w->aggregate, w->args[0]->type, w->offset, &type);
        if (status != DB_OK) return status;
    }
    status = prepare_frame(c, w, &info);
    if (status != DB_OK) return status;
    memset(&text, 0, sizeof(text));
    for (j = 0; j < c->m && status == DB_OK; j++) {
        status = frame_of(c, w, &info, j, &f);
        if (status == DB_OK) status = collect_frame(c, w, &f, type, &text, &result);
        if (status != DB_OK) break;
        /* The row keeps a copy among the buffered text; the built value
         * (but LISTAGG's reused buffer) is freed. */
        held = result;
        status = db_hold_text_bump(s->db, &held, 1, &s->window_text, &s->window_cursor, &s->window_room, NULL);
        if (w->aggregate != AGG_LISTAGG) db_value_release(s->db, &result);
        if (status == DB_OK) CELL(c, j, w->slot) = held;
    }
    db_free(s->db, text.data);
    return status;
}

static db_status_t aggregate_partition(window_ctx_t *c, const db_window_t *w)
{
    db_aggregate_t agg;
    window_state_t running, other;
    frame_info_t info;
    frame_t f;
    size_t j, i, previous_lo, previous_hi;
    db_value_t result;
    int valid;
    db_status_t status;
    if (w->aggregate == AGG_COUNT || w->aggregate == AGG_COUNT_IF) return count_partition(c, w);
    if (w->aggregate == AGG_LISTAGG || w->aggregate == AGG_ARRAY_AGG || DB_DOCUMENT_AGG(w->aggregate))
        return collect_partition(c, w);
    if ((w->aggregate == AGG_MIN || w->aggregate == AGG_MAX) && w->exclude == EXCLUDE_NO_OTHERS)
        return extreme_partition(c, w);
    memset(&agg, 0, sizeof(agg));
    agg.kind = w->aggregate;
    agg.average_offset = offsetof(window_state_t, average);
    status = prepare_frame(c, w, &info);
    if (status != DB_OK) return status;
    valid = 0;
    previous_lo = previous_hi = 0;
    db_value_clear(&result);
    for (j = 0; j < c->m; j++) {
        status = frame_of(c, w, &info, j, &f);
        if (status != DB_OK) return status;
        if (f.pieces == 1 && w->exclude == EXCLUDE_NO_OTHERS) {
            if (valid && f.lo[0] == previous_lo && f.hi[0] >= previous_hi) {
                if (f.hi[0] > previous_hi) {
                    status = fold_range(c, w, &agg, &running, previous_hi, f.hi[0]);
                    if (status != DB_OK) return status;
                    status = state_result(c->s->db, w, &running, &result);
                    if (status != DB_OK) return status;
                }
            } else {
                state_init(w, &running);
                status = fold_range(c, w, &agg, &running, f.lo[0], f.hi[0]);
                if (status != DB_OK) return status;
                status = state_result(c->s->db, w, &running, &result);
                if (status != DB_OK) return status;
            }
            valid = 1;
            previous_lo = f.lo[0];
            previous_hi = f.hi[0];
        } else {
            state_init(w, &other);
            for (i = 0; i < f.pieces; i++) {
                status = fold_range(c, w, &agg, &other, f.lo[i], f.hi[i]);
                if (status != DB_OK) return status;
            }
            status = state_result(c->s->db, w, &other, &result);
            if (status != DB_OK) return status;
            valid = 0;
        }
        CELL(c, j, w->slot) = result;
    }
    return DB_OK;
}

/* Non-NULL argument positions, for IGNORE NULLS. */
static size_t collect_values(window_ctx_t *c, const db_window_t *w)
{
    size_t j, n;
    n = 0;
    for (j = 0; j < c->m; j++)
        if (CELL(c, j, w->arg_slot[0]).type != DB_NULL) c->scratch[n++] = j;
    return n;
}

static size_t lower_position(const size_t *positions, size_t n, size_t key)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = n;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (positions[mid] < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static db_status_t value_partition(window_ctx_t *c, const db_window_t *w)
{
    frame_info_t info;
    frame_t f;
    size_t j, i, n, values, first, count, wanted, found;
    unsigned long nth;
    db_status_t status;
    values = w->ignore_nulls ? collect_values(c, w) : 0;
    status = prepare_frame(c, w, &info);
    if (status != DB_OK) return status;
    for (j = 0; j < c->m; j++) {
        if (DB_INTERRUPTED(c->s->db)) return DB_CANCELLED;
        db_value_clear(&CELL(c, j, w->slot));
        nth = 1;
        if (w->fn == WIN_NTH_VALUE) {
            const db_value_t *v;
            v = &CELL(c, j, w->arg_slot[1]);
            if (v->type == DB_NULL) continue;
            if (!whole_count(v, &nth) || !nth)
                return db_fail(c->s->db, DB_RANGE, w->offset, "NTH_VALUE position must be positive");
        }
        status = frame_of(c, w, &info, j, &f);
        if (status != DB_OK) return status;
        found = DB_NONE;
        wanted = nth > (unsigned long)DB_NONE ? DB_NONE : (size_t)nth;
        if (w->fn == WIN_LAST_VALUE || w->from_last) {
            /* LAST_VALUE is NTH_VALUE (x, 1) FROM LAST. */
            for (i = f.pieces; i-- > 0 && found == DB_NONE;) {
                if (!w->ignore_nulls) {
                    count = f.hi[i] - f.lo[i];
                    if (wanted <= count) found = f.hi[i] - wanted;
                } else {
                    n = lower_position(c->scratch, values, f.hi[i]);
                    count = n - lower_position(c->scratch, values, f.lo[i]);
                    if (wanted <= count) found = c->scratch[n - wanted];
                }
                if (found == DB_NONE) wanted -= count;
            }
        } else {
            for (i = 0; i < f.pieces && found == DB_NONE; i++) {
                if (!w->ignore_nulls) {
                    count = f.hi[i] - f.lo[i];
                    if (wanted <= count) found = f.lo[i] + wanted - 1;
                } else {
                    first = lower_position(c->scratch, values, f.lo[i]);
                    count = lower_position(c->scratch, values, f.hi[i]) - first;
                    if (wanted <= count) found = c->scratch[first + wanted - 1];
                }
                if (found == DB_NONE) wanted -= count;
            }
        }
        if (found != DB_NONE) CELL(c, j, w->slot) = CELL(c, found, w->arg_slot[0]);
    }
    return DB_OK;
}

static db_status_t offset_partition(window_ctx_t *c, const db_window_t *w)
{
    size_t j, values, before, target;
    unsigned long offset;
    const db_value_t *v;
    int lag;
    lag = w->fn == WIN_LAG;
    values = w->ignore_nulls ? collect_values(c, w) : 0;
    before = 0;
    for (j = 0; j < c->m; j++) {
        if (DB_INTERRUPTED(c->s->db)) return DB_CANCELLED;
        db_value_clear(&CELL(c, j, w->slot));
        offset = 1;
        if (w->arg_count > 1) {
            v = &CELL(c, j, w->arg_slot[1]);
            if (v->type == DB_NULL) continue;
            if (!whole_count(v, &offset))
                return db_fail(c->s->db, DB_RANGE, w->offset, "window offset must not be negative");
        }
        target = DB_NONE;
        if (!w->ignore_nulls || !offset) {
            if (lag) { if (offset <= (unsigned long)j) target = j - (size_t)offset; }
            else if (offset < (unsigned long)(c->m - j)) target = j + (size_t)offset;
        } else {
            /* before counts non-NULL values at positions below j. */
            while (before < values && c->scratch[before] < j) before++;
            if (lag) {
                if (offset <= (unsigned long)before) target = c->scratch[before - (size_t)offset];
            } else {
                size_t after;
                after = before + (before < values && c->scratch[before] == j);
                if (offset <= (unsigned long)(values - after))
                    target = c->scratch[after + (size_t)offset - 1];
            }
        }
        if (target != DB_NONE) CELL(c, j, w->slot) = CELL(c, target, w->arg_slot[0]);
        else if (w->arg_count > 2) CELL(c, j, w->slot) = CELL(c, j, w->arg_slot[2]);
    }
    return DB_OK;
}

static db_status_t ntile_partition(window_ctx_t *c, const db_window_t *w)
{
    size_t j, size, extra;
    unsigned long buckets, bucket;
    const db_value_t *v;
    for (j = 0; j < c->m; j++) {
        v = &CELL(c, j, w->arg_slot[0]);
        if (v->type == DB_NULL) {
            db_value_clear(&CELL(c, j, w->slot));
            continue;
        }
        if (!whole_count(v, &buckets) || !buckets)
            return db_fail(c->s->db, DB_RANGE, w->offset, "NTILE bucket count must be positive");
        if (buckets >= (unsigned long)c->m) bucket = (unsigned long)j + 1UL;
        else {
            size = c->m / (size_t)buckets;
            extra = c->m % (size_t)buckets;
            if (j < extra * (size + 1)) bucket = (unsigned long)(j / (size + 1)) + 1UL;
            else bucket = (unsigned long)(extra + (j - extra * (size + 1)) / size) + 1UL;
        }
        CELL(c, j, w->slot) = count_value(bucket);
    }
    return DB_OK;
}

/* LOCF: the last non-NULL value at or before each row. */
static db_status_t locf_partition(window_ctx_t *c, const db_window_t *w)
{
    size_t j, last;
    last = DB_NONE;
    for (j = 0; j < c->m; j++) {
        if (CELL(c, j, w->arg_slot[0]).type != DB_NULL) last = j;
        db_value_clear(&CELL(c, j, w->slot));
        if (last != DB_NONE) CELL(c, j, w->slot) = CELL(c, last, w->arg_slot[0]);
    }
    return DB_OK;
}

/* A gap-filling position as a number: seconds for datetimes and intervals,
 * the row's place when there is none. 0 for a NULL. */
static int position_of(window_ctx_t *c, const db_window_t *w, size_t j, double *out)
{
    const db_value_t *v;
    if (w->arg_count < 2) {
        *out = (double)j;
        return 1;
    }
    v = &CELL(c, j, w->arg_slot[1]);
    if (v->type == DB_NULL) return 0;
    if (db_is_numeric(v->type)) *out = db_to_double(v);
    else if (db_is_interval(v->type)) *out = db_interval_length(v) / (v->type == DB_INTERVAL_YM ? 1.0 : 1000000.0);
    else *out = ((double)v->u.temporal.day * 86400.0 + (double)v->u.temporal.second) +
                (double)v->u.temporal.microsecond / 1000000.0;
    return 1;
}

/* INTERPOLATE: a number, or a NULL between two numbers drawn on the line
 * between them at its position. */
static db_status_t interpolate_partition(window_ctx_t *c, const db_window_t *w)
{
    size_t j, before, after;
    db_status_t status;
    before = DB_NONE;
    after = 0;
    for (j = 0; j < c->m; j++) {
        const db_value_t *v;
        double x0, x1, x, y0, y1;
        v = &CELL(c, j, w->arg_slot[0]);
        db_value_clear(&CELL(c, j, w->slot));
        if (v->type != DB_NULL) {
            before = j;
            status = db_double_value(c->s->db, db_to_double(v), w->offset, &CELL(c, j, w->slot));
            if (status != DB_OK) return status;
            continue;
        }
        if (before == DB_NONE) continue;
        if (after <= j)
            for (after = j + 1; after < c->m && CELL(c, after, w->arg_slot[0]).type == DB_NULL; after++) {}
        if (after >= c->m) continue;
        if (!position_of(c, w, before, &x0) || !position_of(c, w, after, &x1) || !position_of(c, w, j, &x) ||
            x1 == x0)
            continue;
        y0 = db_to_double(&CELL(c, before, w->arg_slot[0]));
        y1 = db_to_double(&CELL(c, after, w->arg_slot[0]));
        status = db_double_value(c->s->db, y0 + (y1 - y0) * (x - x0) / (x1 - x0), w->offset, &CELL(c, j, w->slot));
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t window_partition(window_ctx_t *c, const db_window_t *w)
{
    size_t j, g;
    db_status_t status;
    switch (w->fn) {
    case WIN_AGGREGATE: return aggregate_partition(c, w);
    case WIN_LAG: case WIN_LEAD: return offset_partition(c, w);
    case WIN_NTILE: return ntile_partition(c, w);
    case WIN_FIRST_VALUE: case WIN_LAST_VALUE: case WIN_NTH_VALUE: return value_partition(c, w);
    case WIN_LOCF: return locf_partition(c, w);
    case WIN_INTERPOLATE: return interpolate_partition(c, w);
    default: break;
    }
    for (j = 0; j < c->m; j++) {
        g = c->group_of[j];
        status = DB_OK;
        if (w->fn == WIN_ROW_NUMBER) CELL(c, j, w->slot) = count_value((unsigned long)j + 1UL);
        else if (w->fn == WIN_RANK)
            CELL(c, j, w->slot) = count_value((unsigned long)c->group_start[g] + 1UL);
        else if (w->fn == WIN_DENSE_RANK) CELL(c, j, w->slot) = count_value((unsigned long)g + 1UL);
        else if (w->fn == WIN_PERCENT_RANK)
            status = db_double_value(c->s->db, c->m > 1 ?
                (double)c->group_start[g] / (double)(c->m - 1) : 0.0, w->offset, &CELL(c, j, w->slot));
        else status = db_double_value(c->s->db, (double)c->group_start[g + 1] / (double)c->m,
                                      w->offset, &CELL(c, j, w->slot));
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* Compute every call that shares one sort, partition by partition. */
static db_status_t sort_windows(window_ctx_t *c, size_t sort_index, size_t n,
                                size_t *perm, size_t *group_of, size_t *group_start)
{
    db_stmt_t *s;
    db_window_t *w;
    size_t i, end, j, k, partitions, keys;
    db_status_t status;
    s = c->s;
    partitions = c->sort ? c->sort->partitions : 0;
    keys = c->sort ? c->sort->keys : 0;
    for (i = 0; i < n; i = end) {
        for (end = i + 1; end < n; end++) {
            if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
            if (partitions && compare_keys(c->rows, c->width, c->sort, perm[i], perm[end], 0, partitions))
                break;
        }
        c->perm = perm + i;
        c->m = end - i;
        c->groups = 0;
        for (j = 0; j < c->m; j++) {
            if (!j || (keys > partitions &&
                       compare_keys(c->rows, c->width, c->sort, c->perm[j - 1], c->perm[j], partitions, keys)))
                group_start[c->groups++] = j;
            group_of[j] = c->groups - 1;
        }
        group_start[c->groups] = c->m;
        c->group_of = group_of;
        c->group_start = group_start;
        for (k = 0; k < ds_vec_size(&s->windows); k++) {
            w = *(db_window_t **)ds_vec_at(&s->windows, k);
            if (w->sort != sort_index) continue;
            status = window_partition(c, w);
            if (status != DB_OK) return status;
        }
    }
    return DB_OK;
}

/* The leading cells of a buffered tuple use the result layout. Phase-two
 * outputs are written in place so QUALIFY can read them by alias. */
static db_status_t emit_row(db_stmt_t *s, db_value_t *row)
{
    db_projection_t *p;
    db_order_t *key;
    db_value_t test;
    size_t i;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&s->projections); i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (!p->window) continue;
        status = db_eval(s, p->program, row, &row[i]);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&s->order); i++) {
        key = (db_order_t *)ds_vec_at(&s->order, i);
        if (!key->window || !key->program) continue;
        status = db_eval(s, key->program, row, &row[key->slot]);
        if (status != DB_OK) return status;
    }
    if (s->qualify_predicate) {
        status = db_eval(s, s->qualify_predicate, row, &test);
        if (status != DB_OK) return status;
        if (test.type != DB_BOOLEAN || !test.u.basic.integer) return DB_OK;
    }
    memcpy(s->candidate, row, s->results.elem_size);
    return db_emit_window_row(s, s->candidate);
}

/* Whether the rows already arrive in the window's order, as a scan in key
 * order gives ORDER BY the key: then the stable sort keeps them so. */
static int in_window_order(const window_ctx_t *c, size_t n)
{
    const db_value_t *x, *y;
    size_t i, k;
    int cmp;
    for (i = 1; i < n; i++) {
        for (k = 0; k < c->sort->keys; k++) {
            x = &c->rows[(i - 1) * c->width + c->sort->slots[k]];
            y = &c->rows[i * c->width + c->sort->slots[k]];
            if (x->type == DB_INTEGER && y->type == DB_INTEGER) {
                if (x->u.basic.integer == y->u.basic.integer) continue;
                cmp = x->u.basic.integer < y->u.basic.integer ? -1 : 1;
                if (c->sort->descending[k]) cmp = -cmp;
                if (cmp > 0) return 0;
                break;
            }
            cmp = compare_keys(c->rows, c->width, c->sort, i - 1, i, k, k + 1);
            if (cmp > 0) return 0;
            if (cmp < 0) break;
        }
    }
    return 1;
}

/* The stable order compare_positions gives, by radix passes when the
 * keys allow (db_radix_keys); 0 to sort by comparisons instead. */
#define RADIX_WINDOW_KEYS 8
static int radix_window(const window_ctx_t *c, size_t *perm, size_t n)
{
    db_keyed_t *items;
    db_error_t saved_error;
    db_status_t saved_kind;
    int descending[RADIX_WINDOW_KEYS], nulls_first[RADIX_WINDOW_KEYS], done;
    size_t i, k;
    if (n >= 2 && in_window_order(c, n)) {
        for (i = 0; i < n; i++) perm[i] = i;
        return 1;
    }
    if (n < 2 || c->sort->keys > RADIX_WINDOW_KEYS || n > DB_NONE / (2 * sizeof(*items))) return 0;
    for (k = 0; k < c->sort->keys; k++) {
        descending[k] = c->sort->descending[k];
        nulls_first[k] = c->sort->nulls_first[k];
    }
    saved_error = c->s->db->error;
    saved_kind = c->s->db->allocation_error;
    items = (db_keyed_t *)db_alloc(c->s->db, 2 * n * sizeof(*items));
    if (!items) {
        c->s->db->error = saved_error;
        c->s->db->allocation_error = saved_kind;
        return 0;
    }
    for (i = 0; i < n; i++) items[i].record = c->rows + i * c->width;
    done = db_radix_keys(items, n, items + n, c->sort->slots, descending, nulls_first, c->sort->keys);
    if (done)
        for (i = 0; i < n; i++) perm[i] = (size_t)((const db_value_t *)items[i].record - c->rows) / c->width;
    db_free(c->s->db, items);
    return done;
}

db_status_t db_window_finish(db_stmt_t *s)
{
    window_ctx_t c;
    size_t n, i, k, sorts, *perm, *scratch, *group_of, *group_start;
    db_window_t *w;
    int used;
    db_status_t status;
    n = ds_vec_size(&s->window_rows);
    memset(&c, 0, sizeof(c));
    c.s = s;
    c.rows = (db_value_t *)ds_vec_data(&s->window_rows);
    c.width = s->window_width;
    perm = scratch = group_of = group_start = NULL;
    status = DB_OK;
    if (n) {
        perm = (size_t *)db_calloc(s->db, n, sizeof(size_t));
        scratch = (size_t *)db_calloc(s->db, n + 1, sizeof(size_t));
        group_of = (size_t *)db_calloc(s->db, n, sizeof(size_t));
        group_start = (size_t *)db_calloc(s->db, n + 1, sizeof(size_t));
        if (!perm || !scratch || !group_of || !group_start) status = db_alloc_error(s->db);
        for (i = 0; status == DB_OK && i < n; i++) perm[i] = i;
    }
    sorts = ds_vec_size(&s->window_sorts);
    c.scratch = scratch;
    /* Unsorted calls first, so the last sort supplies the natural output order. */
    for (k = 0; status == DB_OK && n && k <= sorts; k++) {
        size_t index;
        index = k ? k - 1 : DB_NONE;
        used = 0;
        for (i = 0; i < ds_vec_size(&s->windows); i++) {
            w = *(db_window_t **)ds_vec_at(&s->windows, i);
            if (w->sort == index) used = 1;
        }
        if (!used) continue;
        c.sort = index == DB_NONE ? NULL : *(db_window_sort_t **)ds_vec_at(&s->window_sorts, index);
        if (c.sort) {
            for (i = 0; i < n; i++) perm[i] = i;
            if (!radix_window(&c, perm, n))
                ds_merge_sort(perm, n, sizeof(size_t), compare_positions, &c, scratch);
        }
        status = sort_windows(&c, index, n, perm, group_of, group_start);
    }
    for (i = 0; status == DB_OK && i < n; i++) {
        if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
        status = emit_row(s, c.rows + perm[i] * c.width);
    }
    db_free(s->db, perm);
    db_free(s->db, scratch);
    db_free(s->db, group_of);
    db_free(s->db, group_start);
    return status;
}
