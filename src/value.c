#include "internal.h"
#include <math.h>

static int accepts(int actual, int wanted)
{
    return actual == wanted || actual == DB_NULL || actual == DB_UNKNOWN;
}

/* Shared by grouped aggregates and aggregate window calls. */
db_status_t db_aggregate_type(db_t *db, db_aggregate_kind_t kind, int result,
                              size_t offset, int *out)
{
    if (DB_PAIR_AGGREGATE(kind)) {
        if (result != DB_PAIR) return db_fail(db, DB_TYPE, offset, "aggregate requires two numeric inputs");
        *out = kind == AGG_REGR_COUNT ? DB_INTEGER : DB_DOUBLE;
        return DB_OK;
    }
    if (DB_HYPOTHETICAL(kind)) {
        *out = kind <= AGG_HYPOTHETICAL_DENSE_RANK ? DB_BIGINT : DB_DOUBLE;
        return DB_OK;
    }
    if (kind == AGG_ARRAY_AGG || kind == AGG_COLLECT) {
        if (db_is_collection(result) || result == DB_PAIR)
            return db_fail(db, DB_TYPE, offset, "a collection's elements cannot be collections");
        *out = (kind == AGG_ARRAY_AGG ? DB_ARRAY : DB_MULTISET) + (result == DB_UNKNOWN ? DB_NULL : result);
        return DB_OK;
    }
    if (kind == AGG_FUSION || kind == AGG_INTERSECTION) {
        if (!db_is_multiset(result) && result != DB_NULL && result != DB_UNKNOWN)
            return db_fail(db, DB_TYPE, offset, "FUSION and INTERSECTION aggregate multisets");
        *out = db_is_multiset(result) ? result : DB_MULTISET;
        return DB_OK;
    }
    if (kind == AGG_LISTAGG) {
        if (!accepts(result, DB_TEXT)) return db_fail(db, DB_TYPE, offset, "LISTAGG requires character input");
        *out = DB_TEXT;
        return DB_OK;
    }
    if (kind == AGG_PERCENTILE_CONT) {
        if (!accepts(result, DB_INTEGER) && !db_is_numeric(result))
            return db_fail(db, DB_TYPE, offset, "PERCENTILE_CONT requires a numeric sort key");
        *out = DB_DOUBLE;
        return DB_OK;
    }
    if (kind == AGG_PERCENTILE_DISC || kind == AGG_MODE) {
        if (result == DB_PAIR) return db_fail(db, DB_TYPE, offset, "invalid aggregate input");
        *out = result == DB_UNKNOWN ? DB_UNKNOWN : result;
        return DB_OK;
    }
    if ((kind == AGG_SUM || kind == AGG_AVG) && db_is_interval(result)) { *out = result; return DB_OK; }
    if ((kind == AGG_SUM || kind == AGG_AVG || kind >= AGG_VAR_POP) &&
        !accepts(result, DB_INTEGER) && !db_is_wide(result) && result != DB_DOUBLE)
        return db_fail(db, DB_TYPE, offset, "aggregate requires numeric input");
    if (kind >= AGG_VAR_POP) { *out = DB_DOUBLE; return DB_OK; }
    if (kind == AGG_EVERY || kind == AGG_BOOL_OR) {
        if (!accepts(result, DB_BOOLEAN))
            return db_fail(db, DB_TYPE, offset, "aggregate requires BOOLEAN");
        result = DB_BOOLEAN;
    }
    if (kind >= AGG_BIT_AND && kind <= AGG_BIT_XOR) {
        if (!accepts(result, DB_INTEGER) && result != DB_BIGINT)
            return db_fail(db, DB_TYPE, offset, "bit aggregate requires INTEGER or BIGINT");
        if (result != DB_BIGINT) result = DB_INTEGER;
    }
    if (kind == AGG_COUNT_IF) {
        if (!accepts(result,DB_BOOLEAN))
            return db_fail(db,DB_TYPE,offset,"COUNT_IF requires BOOLEAN");
        result = DB_INTEGER;
    }
    if (kind == AGG_AVG) result = result == DB_DOUBLE ? DB_DOUBLE : DB_DECIMAL;
    if (kind == AGG_COUNT || (kind == AGG_SUM && !db_is_wide(result) && result != DB_DOUBLE))
        result = DB_INTEGER;
    *out = result;
    return DB_OK;
}

db_status_t db_check_program(db_stmt_t *stmt, db_program_t *program, int bound)
{
    size_t i;
    size_t top, arity, j, child;
    int a;
    int b;
    int result;
    db_instruction_t *ins;
    db_parameter_t *parameter;
    db_aggregate_t *aggregate;
    top = 0;
    for (i = 0; i < ds_vec_size(&program->code); i++) {
        ins = (db_instruction_t *)ds_vec_at(&program->code, i);
        /* Preserve the postfix program for structural GROUP BY matching.
         * Rebuild branch links after binding, including after key rewrites. */
        arity = ins->op >= OP_ABS ? ins->index :
                ins->op >= OP_ADD ? 2 : ins->op >= OP_NEG ? 1 : 0;
        if (top < arity) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
        if (program->links) {
            /* Operators without operands, such as pattern references, have no children. */
            int plain;
            plain = ins->op != OP_CASE && ins->op != OP_SIMPLE_CASE && ins->op != OP_EXTENDED_CASE &&
                    ins->op != OP_COALESCE;
            child = DB_NONE;
            for (j = top; j > top - arity; j--) {
                size_t root;
                root = stmt->stack[j-1].u.basic.text.size;
                program->links[root].sibling = child;
                if (!program->links[root].plain) plain = 0;
                child = root;
            }
            program->links[i].child = child;
            program->links[i].first = child == DB_NONE ? i : program->links[child].first;
            program->links[i].plain = plain;
        }
        if (ins->op >= OP_ABS) {
            db_status_t status;
            top -= arity;
            status = db_scalar_type(stmt, ins, &stmt->stack[top], &result);
            if (status != DB_OK) return status;
        } else if (ins->op == OP_LITERAL || ins->op == OP_CLOCK || ins->op == OP_ROW_START) result = ins->value.type;
        else if (ins->op == OP_SET_FIELD) result = stmt->compound->types[ins->index];
        else if (ins->op == OP_COLUMN || ins->op == OP_ROW_ID) {
            result = ins->value.type;
            /* A derived column typed by later correlation (db_correlate_types). */
            if (result == DB_UNKNOWN && ins->op == OP_COLUMN) result = db_slot_type(stmt, ins->index);
        } else if (ins->op == OP_GROUP) {
            db_group_key_t *group;
            group = (db_group_key_t *)ds_vec_at(&stmt->groups, ins->index);
            result = group->program->type;
        } else if (ins->op == OP_AGG) {
            db_status_t status;
            aggregate = (db_aggregate_t *)ds_vec_at(&stmt->aggregates, ins->index);
            result = aggregate->argument == NULL ? DB_INTEGER : aggregate->argument->type;
            status = db_aggregate_type(stmt->db, aggregate->kind, result, ins->offset, &result);
            if (status != DB_OK) return status;
        } else if (ins->op == OP_WINDOW) {
            db_status_t status;
            status = db_window_type(stmt, ins, &result);
            if (status != DB_OK) return status;
        } else if (ins->op == OP_SLOT || ins->op == OP_OUTPUT) {
            result = ins->value.u.program->type;
        } else if (ins->op == OP_OUTER) {
            result = ((db_outer_ref_t *)ds_vec_at(&stmt->outer_refs, ins->index))->type;
        } else if (ins->op == OP_VARIABLE) {
            result = ins->value.u.variable.type;
        } else if (ins->op == OP_CASE_VALUE) {
            if (ins->index > i) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
            result = ((db_instruction_t *)ds_vec_at(&program->code, i - ins->index))->result_type;
        } else if (ins->op == OP_PARAM && stmt->function_count) {
            /* A function's parameter has its declared type, like a column. */
            result = stmt->function_types[ins->index].type;
        } else if (ins->op == OP_PARAM) {
            parameter = (db_parameter_t *)ds_vec_at(&stmt->parameters, ins->index);
            if (bound && !parameter->bound)
                return db_fail(stmt->db, DB_STATE, ins->offset, "parameter is not bound");
            result = bound ? (int)parameter->value.type : DB_UNKNOWN;
        } else {
            if (top == 0) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
            b = (int)stmt->stack[--top].u.basic.integer;
            a = b;
            if (ins->op >= OP_ADD) {
                if (top == 0) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
                a = (int)stmt->stack[--top].u.basic.integer;
            }
            if (ins->op == OP_IS_NULL || ins->op == OP_IS_NOT_NULL) result = DB_BOOLEAN;
            else if ((ins->op >= OP_IS_TRUE && ins->op <= OP_IS_NOT_UNKNOWN) ||
                     ins->op == OP_NOT || ins->op == OP_AND || ins->op == OP_OR) {
                if (!accepts(a, DB_BOOLEAN) || !accepts(b, DB_BOOLEAN))
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "logical operators require BOOLEAN");
                result = DB_BOOLEAN;
            } else if (ins->op >= OP_EQ && ins->op <= OP_NOT_DISTINCT) {
                if (a != b && a != DB_NULL && b != DB_NULL &&
                    a != DB_UNKNOWN && b != DB_UNKNOWN && !db_comparable_types(a, b))
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "comparison operands have different types");
                if ((db_is_collection(a) || db_is_collection(b)) && ins->op >= OP_LT && ins->op <= OP_GE)
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "arrays and multisets compare only for equality");
                result = DB_BOOLEAN;
            } else if (db_interval_arithmetic_type(ins->op, a, b) >= 0) {
                result = db_interval_arithmetic_type(ins->op, a, b);
            } else if (db_is_interval(a) || db_is_interval(b)) {
                return db_fail(stmt->db, DB_TYPE, ins->offset, "unsupported interval arithmetic");
            } else if (db_is_temporal(a) || db_is_temporal(b)) {
                result = db_temporal_arithmetic_type(ins->op,a,b);
                if (result < 0)
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "unsupported temporal arithmetic");
            } else if ((ins->op == OP_ADD || ins->op == OP_SUB) &&
                       (a == DB_UNKNOWN || b == DB_UNKNOWN) &&
                       (accepts(a,DB_INTEGER) && accepts(b,DB_INTEGER))) {
                result = DB_UNKNOWN;
            } else {
                if ((!accepts(a, DB_INTEGER) && !db_is_numeric(a)) ||
                    (!accepts(b, DB_INTEGER) && !db_is_numeric(b)))
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "arithmetic requires numeric inputs");
                result = a == DB_DOUBLE || b == DB_DOUBLE ? DB_DOUBLE :
                         a == DB_DECIMAL || b == DB_DECIMAL ? DB_DECIMAL :
                         a == DB_BIGINT || b == DB_BIGINT ? DB_BIGINT : DB_INTEGER;
            }
        }
        ins->result_type = result;
        stmt->stack[top].u.basic.text.size = i;
        stmt->stack[top++].u.basic.integer = result;
    }
    if (top != 1) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
    program->type = (int)stmt->stack[0].u.basic.integer;
    if (program->condition && !accepts(program->type, DB_BOOLEAN))
        return db_fail(stmt->db, DB_TYPE, 0, "predicate requires BOOLEAN");
    return DB_OK;
}

static unsigned long magnitude(long value)
{
    return value < 0 ? 0UL - (unsigned long)value : (unsigned long)value;
}

static long signed_magnitude(unsigned long value, int negative)
{
    if (!negative) return (long)value;
    if (value == 2147483648UL) return DB_INTEGER_MIN;
    return -(long)value;
}

static db_status_t arithmetic(db_t *db, db_op_t op, long a, long b,
                               size_t offset, long *out)
{
    unsigned long x;
    unsigned long y;
    unsigned long limit;
    int negative;
    if (op == OP_ADD) {
        if ((b > 0 && a > DB_INTEGER_MAX - b) ||
            (b < 0 && a < DB_INTEGER_MIN - b)) goto overflow;
        *out = a + b;
    } else if (op == OP_SUB) {
        if ((b < 0 && a > DB_INTEGER_MAX + b) ||
            (b > 0 && a < DB_INTEGER_MIN + b)) goto overflow;
        *out = a - b;
    } else {
        x = magnitude(a); y = magnitude(b);
        negative = (a < 0) != (b < 0);
        limit = negative ? 2147483648UL : 2147483647UL;
        if (op == OP_MUL) {
            if (y != 0 && x > limit / y) goto overflow;
            *out = signed_magnitude(x * y, negative);
        } else {
            if (y == 0) return db_fail(db, DB_RANGE, offset, "division by zero");
            if (op == OP_REM) {
                *out = signed_magnitude(x % y, a < 0);
                return DB_OK;
            }
            if (x / y > limit) goto overflow;
            /* Unsigned division fixes rounding toward zero on C89 hosts. */
            *out = signed_magnitude(x / y, negative);
        }
    }
    return DB_OK;
overflow:
    return db_fail(db, DB_RANGE, offset, "INTEGER overflow");
}

/* Strip the fixed-width operand's U+0020 padding for both ordering and hashing. */
size_t db_text_key_size(const db_value_t *cell)
{
    size_t n;
    n = cell->u.basic.text.size;
    if (cell->u.basic.integer)
        while (n && cell->u.basic.text.data[n-1] == ' ') n--;
    return n;
}

/* Bound operands have a common type. NULL sorts below all non-NULL values. */
int db_compare_values(const db_value_t *a, const db_value_t *b)
{
    size_t length, left, right;
    int cmp;
    if (a->type == DB_INTEGER && b->type == DB_INTEGER)
        return (a->u.basic.integer > b->u.basic.integer) - (a->u.basic.integer < b->u.basic.integer);
    if (a->type == DB_NULL || b->type == DB_NULL)
        return (a->type != DB_NULL) - (b->type != DB_NULL);
    if (a->type == DB_DOUBLE || b->type == DB_DOUBLE) {
        double x, y;
        x = db_to_double(a);
        y = db_to_double(b);
        return (x > y) - (x < y);
    }
    if (db_is_wide(a->type) || db_is_wide(b->type) || db_is_interval(a->type)) return db_numeric_compare(a,b);
    if (db_is_collection(a->type)) return db_collection_compare(a, b);
    if (db_is_temporal(a->type)) {
        if (a->u.temporal.day != b->u.temporal.day)
            return a->u.temporal.day < b->u.temporal.day ? -1 : 1;
        if (a->u.temporal.second != b->u.temporal.second)
            return a->u.temporal.second < b->u.temporal.second ? -1 : 1;
        return (a->u.temporal.microsecond > b->u.temporal.microsecond) -
               (a->u.temporal.microsecond < b->u.temporal.microsecond);
    }
    if (!db_is_string(a->type))
        return (a->u.basic.integer > b->u.basic.integer) - (a->u.basic.integer < b->u.basic.integer);
    left = db_text_key_size(a);
    right = db_text_key_size(b);
    length = left < right ? left : right;
    cmp = length ? memcmp(a->u.basic.text.data, b->u.basic.text.data, length) : 0;
    if (cmp != 0) return (cmp > 0) - (cmp < 0);
    return (left > right) - (left < right);
}

db_status_t db_apply(db_t *db, db_op_t op, const db_value_t *a,
                      const db_value_t *b, size_t offset, db_value_t *out)
{
    int comparison;
    db_value_clear(out);
    /* Two INTEGERs take the same paths as below without the type tests. */
    if (a->type == DB_INTEGER && b->type == DB_INTEGER && op >= OP_ADD && op <= OP_GE) {
        if (op >= OP_EQ) {
            comparison = (a->u.basic.integer > b->u.basic.integer) - (a->u.basic.integer < b->u.basic.integer);
            out->type = DB_BOOLEAN;
            switch (op) {
            case OP_EQ: out->u.basic.integer = comparison == 0; break;
            case OP_NE: out->u.basic.integer = comparison != 0; break;
            case OP_LT: out->u.basic.integer = comparison < 0; break;
            case OP_LE: out->u.basic.integer = comparison <= 0; break;
            case OP_GT: out->u.basic.integer = comparison > 0; break;
            default: out->u.basic.integer = comparison >= 0; break;
            }
            return DB_OK;
        }
        out->type = DB_INTEGER;
        return arithmetic(db, op, a->u.basic.integer, b->u.basic.integer, offset, &out->u.basic.integer);
    }
    if (op == OP_DISTINCT || op == OP_NOT_DISTINCT) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = (db_compare_values(a, b) == 0) == (op == OP_NOT_DISTINCT);
        return DB_OK;
    }
    if (op >= OP_IS_TRUE && op <= OP_IS_NOT_UNKNOWN) {
        int test;
        test = a->type == DB_NULL ? 2 : (a->u.basic.integer ? 0 : 1);
        out->type = DB_BOOLEAN;
        out->u.basic.integer = op <= OP_IS_UNKNOWN ? test == (int)(op - OP_IS_TRUE) :
                                             test != (int)(op - OP_IS_NOT_TRUE);
        return DB_OK;
    }
    if (op == OP_IS_NULL || op == OP_IS_NOT_NULL) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = (a->type == DB_NULL) == (op == OP_IS_NULL);
        return DB_OK;
    }
    if (op == OP_AND || op == OP_OR) {
        if (op == OP_AND && ((a->type != DB_NULL && !a->u.basic.integer) ||
                              (b->type != DB_NULL && !b->u.basic.integer))) {
            out->type = DB_BOOLEAN; out->u.basic.integer = 0;
        } else if (op == OP_OR && ((a->type != DB_NULL && a->u.basic.integer) ||
                                    (b->type != DB_NULL && b->u.basic.integer))) {
            out->type = DB_BOOLEAN; out->u.basic.integer = 1;
        } else if (a->type != DB_NULL && b->type != DB_NULL) {
            out->type = DB_BOOLEAN; out->u.basic.integer = op == OP_AND;
        }
        return DB_OK;
    }
    if (a->type == DB_NULL || (op >= OP_ADD && b->type == DB_NULL)) return DB_OK;
    if ((op == OP_NEG || op == OP_POS || (op >= OP_ADD && op <= OP_DIV)) &&
        (db_is_interval(a->type) || db_is_interval(b->type) ||
         (op == OP_SUB && db_interval_arithmetic_type(op, a->type, b->type) == DB_INTERVAL_DT)))
        return db_interval_arithmetic(db,op,a,b,offset,out);
    if ((op == OP_ADD || op == OP_SUB) && (db_is_temporal(a->type) || db_is_temporal(b->type)))
        return db_temporal_arithmetic(db,op,a,b,offset,out);
    if ((op == OP_POS || op == OP_NEG || (op >= OP_ADD && op <= OP_REM)) &&
        (a->type == DB_DOUBLE || b->type == DB_DOUBLE)) {
        double x, y, r;
        x = db_to_double(a);
        y = db_to_double(b);
        if ((op == OP_DIV || op == OP_REM) && y == 0.0)
            return db_fail(db, DB_RANGE, offset, "division by zero");
        switch (op) {
        case OP_NEG: r = -x; break;
        case OP_ADD: r = x + y; break;
        case OP_SUB: r = x - y; break;
        case OP_MUL: r = x * y; break;
        case OP_DIV: r = x / y; break;
        case OP_REM: r = fmod(x, y); break;
        default: r = x; break;
        }
        return db_double_value(db, r, offset, out);
    }
    if ((op == OP_POS || op == OP_NEG || (op >= OP_ADD && op <= OP_REM)) &&
        (db_is_wide(a->type) || db_is_wide(b->type)))
        return db_numeric_op(db,op,a,b,offset,out);
    if (op == OP_NOT) {
        out->type = DB_BOOLEAN; out->u.basic.integer = !a->u.basic.integer;
    } else if (op == OP_NEG || op == OP_POS) {
        if (op == OP_NEG && a->u.basic.integer == DB_INTEGER_MIN)
            return db_fail(db, DB_RANGE, offset, "INTEGER overflow");
        out->type = DB_INTEGER;
        out->u.basic.integer = op == OP_NEG ? -a->u.basic.integer : a->u.basic.integer;
    } else if ((op == OP_EQ || op == OP_NE) && db_is_collection(a->type)) {
        return db_collection_equal(a, b, op == OP_NE, out);
    } else if (op >= OP_EQ && op <= OP_GE) {
        comparison = db_compare_values(a, b);
        out->type = DB_BOOLEAN;
        switch (op) {
        case OP_EQ: out->u.basic.integer = comparison == 0; break;
        case OP_NE: out->u.basic.integer = comparison != 0; break;
        case OP_LT: out->u.basic.integer = comparison < 0; break;
        case OP_LE: out->u.basic.integer = comparison <= 0; break;
        case OP_GT: out->u.basic.integer = comparison > 0; break;
        default: out->u.basic.integer = comparison >= 0; break;
        }
    } else {
        out->type = DB_INTEGER;
        return arithmetic(db, op, a->u.basic.integer, b->u.basic.integer, offset, &out->u.basic.integer);
    }
    return DB_OK;
}

static db_value_t leaf(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *row)
{
    if (ins->op == OP_COLUMN || ins->op == OP_SET_FIELD || ins->op == OP_GROUP ||
        ins->op == OP_WINDOW || ins->op == OP_SLOT || ins->op == OP_OUTPUT) return row[ins->index];
    if (ins->op == OP_ROW_ID) {
        unsigned long id;
        id = ins->index ? ((db_join_t *)ds_vec_at(&stmt->joins, ins->index-1))->current_id :
                          stmt->left_id;
        return db_row_id_value(id);
    }
    if (ins->op == OP_CLOCK) {
        /* CURRENT_TIMESTAMP (p) rounds like a cast to TIMESTAMP (p). */
        static const long quantum[7] = { 1000000L, 100000L, 10000L, 1000L, 100L, 10L, 1L };
        db_value_t now;
        db_temporal_t t;
        long step;
        now = db_clock_value(stmt->db, ins->value.type, stmt->clock_value);
        if (ins->index < 1 || ins->index > 7) return now;
        step = quantum[ins->index - 1];
        t = now.u.temporal;
        t.microsecond = ((t.microsecond + step / 2) / step) * step;
        if (t.microsecond == 1000000L) {
            t.microsecond = 0;
            if (++t.second == 86400L) {
                t.second = 0;
                if (now.type == DB_TIMESTAMP) t.day++;
            }
        }
        if (t.day <= DB_LAST_DAY) now.u.temporal = t;
        else now.u.temporal.microsecond -= now.u.temporal.microsecond % step;
        return now;
    }
    if (ins->op == OP_ROW_START) return db_temporal_part(DB_TIMESTAMP, stmt->db->version_time);
    if (ins->op == OP_AGG) return stmt->aggregate_values[ins->index];
    if (ins->op == OP_PARAM)
        return ((db_parameter_t *)ds_vec_at(&stmt->parameters, ins->index))->value;
    if (ins->op == OP_OUTER)
        return ((db_outer_ref_t *)ds_vec_at(&stmt->outer_refs, ins->index))->value;
    if (ins->op == OP_VARIABLE) return *db_variable(stmt->db, ins->index);
    if (ins->op == OP_CASE_VALUE && stmt->case_depth) return stmt->case_values[stmt->case_depth - 1];
    return ins->value;
}

/* Fast filters. A leaf that db_test reads directly: a column of the row,
 * a bound parameter, an outer reference or a literal. */
static int fast_leaf_op(int op)
{
    return op == OP_COLUMN || op == OP_PARAM || op == OP_OUTER || op == OP_LITERAL || op == OP_VARIABLE;
}

/* Recognize the term or conjunction ending just before end; return the
 * code position where it starts, or DB_NONE when the shape is not fast. */
static size_t fast_parse(db_program_t *p, size_t end)
{
    const db_instruction_t *code, *ins;
    db_fast_term_t *term;
    size_t start, arity, i;
    if (!end) return DB_NONE;
    code = (const db_instruction_t *)ds_vec_data(&p->code);
    ins = code + end - 1;
    if (ins->op == OP_AND) {
        start = fast_parse(p, end - 1);
        return start == DB_NONE ? DB_NONE : fast_parse(p, start);
    }
    if (ins->op >= OP_EQ && ins->op <= OP_GE) arity = 2;
    else if (ins->op == OP_BETWEEN || ins->op == OP_BETWEEN_SYMMETRIC) arity = 3;
    else if (ins->op == OP_IS_NULL || ins->op == OP_IS_NOT_NULL) arity = 1;
    else return DB_NONE;
    if (end - 1 < arity || p->fast_count == DB_FAST_TERMS) return DB_NONE;
    start = end - 1 - arity;
    term = &p->fast[p->fast_count++];
    term->op = (int)ins->op;
    for (i = 0; i < arity; i++) {
        if (!fast_leaf_op((int)code[start + i].op)) return DB_NONE;
        term->operand[i] = start + i;
    }
    return start;
}

static const db_value_t *fast_value(db_stmt_t *s, const db_parameter_t *params,
                                    const db_instruction_t *ins, const db_value_t *row)
{
    if (ins->op == OP_COLUMN) return row + ins->index;
    if (ins->op == OP_PARAM) return &params[ins->index].value;
    if (ins->op == OP_OUTER)
        return &((db_outer_ref_t *)ds_vec_at(&s->outer_refs, ins->index))->value;
    if (ins->op == OP_VARIABLE) return db_variable(s->db, ins->index);
    return &ins->value;
}

/* 1 when the term is TRUE, 0 when it is FALSE or UNKNOWN, -1 when an
 * operand is not an INTEGER and the interpreter must decide. */
static int fast_term(db_stmt_t *s, const db_parameter_t *params, const db_instruction_t *code,
                     const db_fast_term_t *t, const db_value_t *row)
{
    const db_value_t *a, *b, *c;
    long x, lo, hi;
    a = fast_value(s, params, code + t->operand[0], row);
    if (t->op == OP_IS_NULL) return a->type == DB_NULL;
    if (t->op == OP_IS_NOT_NULL) return a->type != DB_NULL;
    b = fast_value(s, params, code + t->operand[1], row);
    c = t->op == OP_BETWEEN || t->op == OP_BETWEEN_SYMMETRIC ?
        fast_value(s, params, code + t->operand[2], row) : b;
    if (a->type == DB_NULL || b->type == DB_NULL || c->type == DB_NULL) return 0;
    if (a->type != DB_INTEGER || b->type != DB_INTEGER || c->type != DB_INTEGER) return -1;
    x = a->u.basic.integer;
    lo = b->u.basic.integer;
    hi = c->u.basic.integer;
    switch (t->op) {
    case OP_EQ: return x == lo;
    case OP_NE: return x != lo;
    case OP_LT: return x < lo;
    case OP_LE: return x <= lo;
    case OP_GT: return x > lo;
    case OP_GE: return x >= lo;
    case OP_BETWEEN_SYMMETRIC:
        if (lo > hi) { long swap; swap = lo; lo = hi; hi = swap; }
        return x >= lo && x <= hi;
    default: return x >= lo && x <= hi;
    }
}

db_status_t db_test(db_stmt_t *s, db_program_t *p, const db_value_t *row)
{
    const db_instruction_t *code;
    db_value_t value;
    db_status_t status;
    size_t i;
    int pass;
    if (!p->fast_state) {
        p->fast_count = 0;
        p->fast_state = fast_parse(p, ds_vec_size(&p->code)) == 0 ? 1 : 2;
    }
    if (p->fast_state == 1) {
        const db_parameter_t *params;
        code = (const db_instruction_t *)ds_vec_data(&p->code);
        params = (const db_parameter_t *)ds_vec_data(&s->parameters);
        for (i = 0; i < p->fast_count; i++) {
            pass = fast_term(s, params, code, &p->fast[i], row);
            if (pass < 0) break;
            if (!pass) return DB_DONE;
        }
        if (i == p->fast_count) return DB_ROW;
    }
    status = db_eval(s, p, row, &value);
    if (status != DB_OK) return status;
    return value.type == DB_BOOLEAN && value.u.basic.integer ? DB_ROW : DB_DONE;
}

/* Only conditional programs need tree traversal. Children share the
 * prepared scratch stack and recursion is limited by the compiler's
 * expression depth check. Siblings, including WHEN arms, are iterative. */
static db_status_t eval_branch(db_stmt_t *s, const db_program_t *p, const db_value_t *row,
                               size_t pc, size_t base, db_value_t *out);

/* The WHEN predicates read the operand as the top of case_values. */
static db_status_t extended_case(db_stmt_t *s, const db_program_t *p, const db_value_t *row,
                                 size_t child, size_t base, const db_value_t *test, db_value_t *out)
{
    db_value_t value;
    size_t arm, depth;
    db_status_t status;
    if (s->case_depth == s->case_capacity) {
        db_value_t *grown;
        size_t capacity;
        capacity = s->case_capacity ? 2 * s->case_capacity : 8;
        grown = (db_value_t *)db_alloc(s->db, capacity * sizeof(*grown));
        if (!grown) return db_alloc_error(s->db);
        if (s->case_depth) memcpy(grown, s->case_values, s->case_depth * sizeof(*grown));
        db_free(s->db, s->case_values);
        s->case_values = grown;
        s->case_capacity = capacity;
    }
    depth = s->case_depth;
    s->case_values[s->case_depth++] = *test;
    while ((arm = p->links[child].sibling) != DB_NONE) {
        status = eval_branch(s, p, row, child, base, &value);
        if (status != DB_OK) { s->case_depth = depth; return status; }
        if (value.type == DB_BOOLEAN && value.u.basic.integer) {
            s->case_depth = depth;
            return eval_branch(s, p, row, arm, base, out);
        }
        child = p->links[arm].sibling;
    }
    s->case_depth = depth;
    return eval_branch(s, p, row, child, base, out);
}

static db_status_t eval_node(db_stmt_t *s, const db_program_t *p, const db_value_t *row,
                               size_t pc, size_t base, db_value_t *out)
{
    const db_instruction_t *ins;
    db_value_t value, test, *args;
    size_t child, arm, n;
    db_status_t status;
    int match;
    ins = (const db_instruction_t *)ds_vec_at((ds_vec_t *)&p->code, pc);
    if (ins->op < OP_NEG) { *out = leaf(s, ins, row); return DB_OK; }
    if (ins->op == OP_SUBQUERY && !ins->index)
        return db_scalar(s, ins, NULL, out);
    child = p->links[pc].child;
    if (ins->op == OP_CASE || ins->op == OP_SIMPLE_CASE || ins->op == OP_EXTENDED_CASE) {
        if (ins->op != OP_CASE) {
            status = eval_branch(s, p, row, child, base, &test);
            if (status != DB_OK) return status;
            child = p->links[child].sibling;
        }
        if (ins->op == OP_EXTENDED_CASE) return extended_case(s, p, row, child, base, &test, out);
        while ((arm = p->links[child].sibling) != DB_NONE) {
            status = eval_branch(s, p, row, child, base, &value);
            if (status != DB_OK) return status;
            match = ins->op == OP_CASE ? value.type == DB_BOOLEAN && value.u.basic.integer :
                test.type != DB_NULL && value.type != DB_NULL && !db_compare_values(&test, &value);
            if (match) return eval_branch(s, p, row, arm, base, out);
            child = p->links[arm].sibling;
        }
        return eval_branch(s, p, row, child, base, out);
    }
    n = 0;
    args = s->stack + base;
    while (child != DB_NONE) {
        status = eval_branch(s, p, row, child, base+n, &value);
        if (status != DB_OK) return status;
        if (ins->op == OP_COALESCE && value.type != DB_NULL) { *out = value; return DB_OK; }
        args[n++] = value;
        child = p->links[child].sibling;
    }
    if (ins->op == OP_COALESCE) { db_value_clear(out); return DB_OK; }
    if (ins->op >= OP_ABS) return db_scalar(s, ins, args, out);
    return db_apply(s->db, ins->op, args, &args[n-1], ins->offset, out);
}

static db_status_t eval_branch(db_stmt_t *s, const db_program_t *p, const db_value_t *row,
                               size_t pc, size_t base, db_value_t *out)
{
    const db_instruction_t *ins;
    db_status_t status;
    status = eval_node(s,p,row,pc,base,out);
    if (status == DB_OK) {
        ins = (const db_instruction_t *)ds_vec_at((ds_vec_t *)&p->code,pc);
        db_widen(out,ins->result_type);
    }
    return status;
}

/* INTEGER programs. Arithmetic, comparisons, logic, CASE and COALESCE over
 * INTEGER and BOOLEAN values run on machine integers, without the copies
 * and type dispatch of the general interpreter. Any other value hands the
 * program back to the general interpreter, which also widens results to
 * other declared types. Errors are raised as the interpreter raises them:
 * both evaluate the same operations in the same order, and evaluation has
 * no other effects, so starting over is safe. */
#define INTEGER_STACK 32
/* C89 leaves the rounding of negative quotients to the compiler; native
 * division serves only when it truncates toward zero, as SQL requires. */
#define TRUNCATING_DIVISION (-7 / 2 == -3 && -7 % 2 == -1)

static int integer_op(db_op_t op, size_t arity, int lazy)
{
    if (op == OP_COLUMN || op == OP_LITERAL || op == OP_PARAM || op == OP_OUTER || op == OP_VARIABLE) return 1;
    if ((op >= OP_NEG && op <= OP_IS_NOT_UNKNOWN) || (op >= OP_ADD && op <= OP_GE) ||
        op == OP_AND || op == OP_OR) return 1;
    if (lazy && (op == OP_CASE || op == OP_SIMPLE_CASE || op == OP_COALESCE)) return 1;
    return (op == OP_ABS && arity == 1) || ((op == OP_MOD || op == OP_NULLIF) && arity == 2);
}

static int integer_program(const db_program_t *p)
{
    const db_instruction_t *code;
    size_t i, n, top, arity;
    db_op_t op;
    code = (const db_instruction_t *)ds_vec_data((ds_vec_t *)&p->code);
    n = ds_vec_size(&p->code);
    top = 0;
    for (i = 0; i < n; i++) {
        op = code[i].op;
        arity = op < OP_NEG ? 0 : op < OP_ADD ? 1 : op < OP_ABS ? 2 : code[i].index;
        if (!integer_op(op, arity, p->links != NULL)) return 0;
        if (op == OP_LITERAL && code[i].value.type != DB_NULL && code[i].value.type != DB_INTEGER &&
            code[i].value.type != DB_BOOLEAN) return 0;
        if (p->links) continue;
        if (top < arity) return 0;
        top = top - arity + 1;
        if (top > INTEGER_STACK) return 0;
    }
    return p->links || top == 1;
}

/* A leaf's value: 0 unless INTEGER, BOOLEAN or NULL. */
static int integer_leaf(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *row,
                        long *v, unsigned char *t)
{
    const db_value_t *x;
    if (ins->op == OP_COLUMN) x = row + ins->index;
    else if (ins->op == OP_PARAM) x = &((const db_parameter_t *)ds_vec_data(&s->parameters))[ins->index].value;
    else if (ins->op == OP_OUTER) x = &((const db_outer_ref_t *)ds_vec_data(&s->outer_refs))[ins->index].value;
    else if (ins->op == OP_VARIABLE) x = db_variable(s->db, ins->index);
    else x = &ins->value;
    if (x->type != DB_INTEGER && x->type != DB_BOOLEAN && x->type != DB_NULL) return 0;
    *t = (unsigned char)x->type;
    *v = x->u.basic.integer;
    return 1;
}

/* Apply an operator to its operands in v[0..] and t[0..]; the result
 * replaces the first. 1 when done or *status holds an error, 0 when the
 * general interpreter must decide. */
static int integer_apply(db_stmt_t *s, const db_instruction_t *ins, long *v, unsigned char *t,
                         db_status_t *status)
{
    long a, b;
    int test;
    a = v[0];
    if (ins->op < OP_ADD) {
        if (ins->op == OP_IS_NULL || ins->op == OP_IS_NOT_NULL) {
            v[0] = (t[0] == DB_NULL) == (ins->op == OP_IS_NULL);
            t[0] = DB_BOOLEAN;
        } else if (ins->op >= OP_IS_TRUE) {
            test = t[0] == DB_NULL ? 2 : (a ? 0 : 1);
            v[0] = ins->op <= OP_IS_UNKNOWN ? test == (int)(ins->op - OP_IS_TRUE) :
                                              test != (int)(ins->op - OP_IS_NOT_TRUE);
            t[0] = DB_BOOLEAN;
        } else if (t[0] == DB_NULL) {
        } else if (ins->op == OP_NOT) {
            v[0] = !a;
            t[0] = DB_BOOLEAN;
        } else if (t[0] != DB_INTEGER) {
            return 0;
        } else if (ins->op == OP_NEG) {
            if (a == DB_INTEGER_MIN) {
                *status = db_fail(s->db, DB_RANGE, ins->offset, "INTEGER overflow");
                return 1;
            }
            v[0] = -a;
        }
    } else if (ins->op < OP_ABS || ins->op == OP_MOD) {
        b = v[1];
        if (ins->op == OP_AND || ins->op == OP_OR) {
            int ka, kb, want;
            want = ins->op == OP_OR;
            ka = t[0] != DB_NULL; kb = t[1] != DB_NULL;
            if ((ka && (a != 0) == want) || (kb && (b != 0) == want)) {
                v[0] = want; t[0] = DB_BOOLEAN;
            } else if (ka && kb) {
                v[0] = !want; t[0] = DB_BOOLEAN;
            } else t[0] = DB_NULL;
        } else if (t[0] == DB_NULL || t[1] == DB_NULL) {
            if (ins->op == OP_DISTINCT || ins->op == OP_NOT_DISTINCT) return 0;
            t[0] = DB_NULL;
        } else if (t[0] != DB_INTEGER || t[1] != DB_INTEGER) {
            return 0;
        } else if (ins->op >= OP_EQ && ins->op <= OP_GE) {
            switch (ins->op) {
            case OP_EQ: v[0] = a == b; break;
            case OP_NE: v[0] = a != b; break;
            case OP_LT: v[0] = a < b; break;
            case OP_LE: v[0] = a <= b; break;
            case OP_GT: v[0] = a > b; break;
            default: v[0] = a >= b; break;
            }
            t[0] = DB_BOOLEAN;
        } else if (ins->op == OP_DISTINCT || ins->op == OP_NOT_DISTINCT) {
            v[0] = (a == b) == (ins->op == OP_NOT_DISTINCT);
            t[0] = DB_BOOLEAN;
        } else {
#if LONG_MAX > 2147483647L
            /* INTEGERs are 32-bit: a wider long holds any sum or product. */
            long r;
            r = ins->op == OP_ADD ? a + b : ins->op == OP_SUB ? a - b : ins->op == OP_MUL ? a * b : 0;
            if ((ins->op == OP_ADD || ins->op == OP_SUB || ins->op == OP_MUL) &&
                r >= DB_INTEGER_MIN && r <= DB_INTEGER_MAX) v[0] = r;
            else
#endif
            {
                *status = arithmetic(s->db, ins->op == OP_MOD ? OP_REM : ins->op, a, b, ins->offset, &v[0]);
                if (*status != DB_OK) return 1;
            }
        }
    } else if (ins->op == OP_NULLIF) {
        if (t[0] != DB_NULL && t[1] != DB_NULL) {
            if (t[0] != t[1]) return 0;
            if (v[0] == v[1]) t[0] = DB_NULL;
        }
    } else {
        /* ABS */
        if (t[0] == DB_BOOLEAN) return 0;
        if (t[0] == DB_INTEGER && a < 0) {
            if (a == DB_INTEGER_MIN) {
                *status = db_fail(s->db, DB_RANGE, ins->offset, "INTEGER overflow");
                return 1;
            }
            v[0] = -a;
        }
    }
    return t[0] == DB_NULL || (int)t[0] == ins->result_type;
}

/* Postfix code[first..last] on the integer stack: the whole of a program
 * without CASE or COALESCE, or such a subtree of one. */
static int integer_range(db_stmt_t *s, const db_instruction_t *code, size_t first, size_t last,
                         const db_value_t *row, long *out, unsigned char *out_type, db_status_t *status)
{
    long v[INTEGER_STACK];
    unsigned char t[INTEGER_STACK];
    const db_instruction_t *ins;
    size_t i, top, arity;
    top = 0;
    for (i = first; i <= last; i++) {
        ins = code + i;
        if (ins->op < OP_NEG) {
            if (top == INTEGER_STACK || !integer_leaf(s, ins, row, &v[top], &t[top])) return 0;
            top++;
            if (t[top - 1] != DB_NULL && (int)t[top - 1] != ins->result_type) return 0;
            continue;
        }
        if (ins->op >= OP_ADD && ins->op <= OP_GE && t[top - 1] == DB_INTEGER && t[top - 2] == DB_INTEGER &&
            ins->result_type == (ins->op >= OP_EQ ? DB_BOOLEAN : DB_INTEGER)) {
            /* The common case inline: two INTEGERs, no error. */
            long a, b, r;
            int done;
            a = v[top - 2];
            b = v[top - 1];
            done = 1;
            switch (ins->op) {
            case OP_EQ: r = a == b; break;
            case OP_NE: r = a != b; break;
            case OP_LT: r = a < b; break;
            case OP_LE: r = a <= b; break;
            case OP_GT: r = a > b; break;
            case OP_GE: r = a >= b; break;
#if LONG_MAX > 2147483647L
            case OP_ADD: r = a + b; done = r >= DB_INTEGER_MIN && r <= DB_INTEGER_MAX; break;
            case OP_SUB: r = a - b; done = r >= DB_INTEGER_MIN && r <= DB_INTEGER_MAX; break;
            case OP_MUL: r = a * b; done = r >= DB_INTEGER_MIN && r <= DB_INTEGER_MAX; break;
#endif
            case OP_DIV:
                done = TRUNCATING_DIVISION && b != 0 && !(a == DB_INTEGER_MIN && b == -1);
                r = done ? a / b : 0;
                break;
            case OP_REM:
                done = TRUNCATING_DIVISION && b != 0 && b != -1;
                r = done ? a % b : 0;
                break;
            default: r = 0; done = 0; break;
            }
            if (done) {
                top--;
                v[top - 1] = r;
                t[top - 1] = (unsigned char)(ins->op >= OP_EQ ? DB_BOOLEAN : DB_INTEGER);
                continue;
            }
        }
        arity = ins->op < OP_ADD ? 1 : ins->op < OP_ABS ? 2 : ins->index;
        top -= arity;
        if (!integer_apply(s, ins, &v[top], &t[top], status)) return 0;
        if (*status != DB_OK) return 1;
        top++;
    }
    *out = v[0];
    *out_type = t[0];
    return 1;
}

/* A program with CASE or COALESCE, by its operand tree, as eval_node. */
static int integer_node(db_stmt_t *s, const db_program_t *p, const db_value_t *row, size_t pc,
                        long *v, unsigned char *t, db_status_t *status)
{
    const db_instruction_t *ins, *code;
    long args[2], test;
    unsigned char types[2], test_type;
    size_t child, arm, n;
    int match;
    code = (const db_instruction_t *)ds_vec_data((ds_vec_t *)&p->code);
    ins = code + pc;
    if (p->links[pc].plain) return integer_range(s, code, p->links[pc].first, pc, row, v, t, status);
    child = p->links[pc].child;
    if (ins->op == OP_CASE || ins->op == OP_SIMPLE_CASE) {
        test = 0;
        test_type = DB_NULL;
        if (ins->op == OP_SIMPLE_CASE) {
            if (!integer_node(s, p, row, child, &test, &test_type, status) || *status != DB_OK)
                return *status != DB_OK;
            child = p->links[child].sibling;
        }
        while ((arm = p->links[child].sibling) != DB_NONE) {
            if (!integer_node(s, p, row, child, &args[0], &types[0], status) || *status != DB_OK)
                return *status != DB_OK;
            if (ins->op == OP_CASE) match = types[0] == DB_BOOLEAN && args[0];
            else {
                if (test_type != DB_NULL && types[0] != DB_NULL && test_type != types[0]) return 0;
                match = test_type != DB_NULL && types[0] != DB_NULL && test == args[0];
            }
            if (match) child = arm;
            else {
                child = p->links[arm].sibling;
                continue;
            }
            break;
        }
        if (!integer_node(s, p, row, child, v, t, status) || *status != DB_OK) return *status != DB_OK;
        return *t == DB_NULL || (int)*t == ins->result_type;
    }
    if (ins->op == OP_COALESCE) {
        *t = DB_NULL;
        *v = 0;
        for (; child != DB_NONE; child = p->links[child].sibling) {
            if (!integer_node(s, p, row, child, v, t, status) || *status != DB_OK) return *status != DB_OK;
            if (*t != DB_NULL) break;
        }
        return *t == DB_NULL || (int)*t == ins->result_type;
    }
    for (n = 0; child != DB_NONE; n++, child = p->links[child].sibling) {
        if (n == 2) return 0;
        if (!integer_node(s, p, row, child, &args[n], &types[n], status) || *status != DB_OK)
            return *status != DB_OK;
    }
    if (!integer_apply(s, ins, args, types, status)) return 0;
    *v = args[0];
    *t = types[0];
    return 1;
}

/* 1 when *out holds the result or *status an error; 0 when the general
 * interpreter must evaluate the program. */
static int eval_integer(db_stmt_t *s, const db_program_t *p, const db_value_t *row,
                        db_value_t *out, db_status_t *status)
{
    long v;
    unsigned char t;
    size_t n;
    int done;
    *status = DB_OK;
    n = ds_vec_size(&p->code);
    done = p->links ? integer_node(s, p, row, n - 1, &v, &t, status) :
           integer_range(s, (const db_instruction_t *)ds_vec_data((ds_vec_t *)&p->code), 0, n - 1, row,
                         &v, &t, status);
    if (!done || *status != DB_OK) return done;
    db_value_clear(out);
    if (t != DB_NULL) {
        out->type = (db_type_t)t;
        out->u.basic.integer = v;
    }
    return 1;
}

db_status_t db_eval(db_stmt_t *stmt, const db_program_t *program,
                     const db_value_t *row, db_value_t *out)
{
    size_t i;
    size_t top;
    db_instruction_t *ins;
    db_value_t a;
    db_value_t b;
    db_value_t result;
    db_status_t status;
    if (ds_vec_size(&program->code) == 1) {
        ins = (db_instruction_t *)ds_vec_data((ds_vec_t *)&program->code);
        if (ins->op < OP_NEG) {
            *out = leaf(stmt,ins,row);
            db_widen(out,ins->result_type);
            return DB_OK;
        }
    }
    if (program->int_state != 2) {
        if (!program->int_state) ((db_program_t *)program)->int_state = integer_program(program) ? 1 : 2;
        if (program->int_state == 1 && eval_integer(stmt, program, row, out, &status)) return status;
    }
    if (program->links)
        return eval_branch(stmt, program, row, ds_vec_size(&program->code)-1, 0, out);
    top = 0;
    for (i = 0; i < ds_vec_size(&program->code); i++) {
        ins = (db_instruction_t *)ds_vec_at((ds_vec_t *)&program->code, i);
        if (ins->op < OP_NEG) result = leaf(stmt, ins, row);
        else if (ins->op >= OP_ABS) {
            top -= ins->index;
            status = db_scalar(stmt, ins, &stmt->stack[top], &result);
            if (status != DB_OK) return status;
        } else {
            b = stmt->stack[--top];
            a = ins->op >= OP_ADD ? stmt->stack[--top] : b;
            status = db_apply(stmt->db, ins->op, &a, &b, ins->offset, &result);
            if (status != DB_OK) return status;
        }
        db_widen(&result,ins->result_type);
        stmt->stack[top++] = result;
    }
    *out = stmt->stack[0];
    return DB_OK;
}
