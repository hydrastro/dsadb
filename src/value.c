#include "internal.h"

static int accepts(int actual, int wanted)
{
    return actual == wanted || actual == DB_NULL || actual == DB_UNKNOWN;
}

db_status_t db_check_program(db_stmt_t *stmt, db_program_t *program, int bound)
{
    size_t i;
    size_t top;
    int a;
    int b;
    int result;
    db_instruction_t *ins;
    db_parameter_t *parameter;
    db_aggregate_t *aggregate;
    top = 0;
    for (i = 0; i < ds_vec_size(&program->code); i++) {
        ins = (db_instruction_t *)ds_vec_at(&program->code, i);
        if (ins->op == OP_LITERAL) result = ins->value.type;
        else if (ins->op == OP_COLUMN) {
            result = ins->value.type;
        } else if (ins->op == OP_GROUP) {
            db_group_key_t *group;
            group = (db_group_key_t *)ds_vec_at(&stmt->groups, ins->index);
            result = group->program->type;
        } else if (ins->op == OP_AGG) {
            aggregate = (db_aggregate_t *)ds_vec_at(&stmt->aggregates, ins->index);
            result = aggregate->argument == NULL ? DB_INTEGER : aggregate->argument->type;
            if (aggregate->kind == AGG_SUM && !accepts(result, DB_INTEGER))
                return db_fail(stmt->db, DB_TYPE, ins->offset, "SUM requires INTEGER");
            if (aggregate->kind == AGG_SUM || aggregate->kind == AGG_COUNT) result = DB_INTEGER;
        } else if (ins->op == OP_PARAM) {
            parameter = (db_parameter_t *)ds_vec_at(&stmt->parameters, ins->index);
            if (bound && !parameter->bound)
                return db_fail(stmt->db, DB_STATE, ins->offset, "parameter is not bound");
            result = bound ? (int)parameter->value.type : DB_UNKNOWN;
        } else {
            if (top == 0) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
            b = (int)stmt->stack[--top].integer;
            a = b;
            if (ins->op >= OP_ADD) {
                if (top == 0) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
                a = (int)stmt->stack[--top].integer;
            }
            if (ins->op == OP_IS_NULL || ins->op == OP_IS_NOT_NULL) result = DB_BOOLEAN;
            else if ((ins->op >= OP_IS_TRUE && ins->op <= OP_IS_NOT_UNKNOWN) ||
                     ins->op == OP_NOT || ins->op == OP_AND || ins->op == OP_OR) {
                if (!accepts(a, DB_BOOLEAN) || !accepts(b, DB_BOOLEAN))
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "logical operators require BOOLEAN");
                result = DB_BOOLEAN;
            } else if (ins->op >= OP_EQ && ins->op <= OP_NOT_DISTINCT) {
                if (a != b && a != DB_NULL && b != DB_NULL &&
                    a != DB_UNKNOWN && b != DB_UNKNOWN)
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "comparison operands have different types");
                result = DB_BOOLEAN;
            } else {
                if (!accepts(a, DB_INTEGER) || !accepts(b, DB_INTEGER))
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "arithmetic requires INTEGER");
                result = DB_INTEGER;
            }
        }
        stmt->stack[top++].integer = result;
    }
    if (top != 1) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
    program->type = (int)stmt->stack[0].integer;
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
            if (x / y > limit) goto overflow;
            /* Unsigned division fixes rounding toward zero on C89 hosts. */
            *out = signed_magnitude(x / y, negative);
        }
    }
    return DB_OK;
overflow:
    return db_fail(db, DB_RANGE, offset, "INTEGER overflow");
}

/* Bound operands have a common type. NULL sorts below all non-NULL values. */
int db_compare_values(const db_value_t *a, const db_value_t *b)
{
    size_t length;
    int cmp;
    if (a->type == DB_NULL || b->type == DB_NULL)
        return (a->type != DB_NULL) - (b->type != DB_NULL);
    if (a->type != DB_TEXT)
        return (a->integer > b->integer) - (a->integer < b->integer);
    length = a->text.size < b->text.size ? a->text.size : b->text.size;
    cmp = length ? memcmp(a->text.data, b->text.data, length) : 0;
    if (cmp != 0) return (cmp > 0) - (cmp < 0);
    return (a->text.size > b->text.size) - (a->text.size < b->text.size);
}

db_status_t db_apply(db_t *db, db_op_t op, const db_value_t *a,
                      const db_value_t *b, size_t offset, db_value_t *out)
{
    int comparison;
    db_value_clear(out);
    if (op == OP_DISTINCT || op == OP_NOT_DISTINCT) {
        out->type = DB_BOOLEAN;
        out->integer = (db_compare_values(a, b) == 0) == (op == OP_NOT_DISTINCT);
        return DB_OK;
    }
    if (op >= OP_IS_TRUE && op <= OP_IS_NOT_UNKNOWN) {
        int test;
        test = a->type == DB_NULL ? 2 : (a->integer ? 0 : 1);
        out->type = DB_BOOLEAN;
        out->integer = op <= OP_IS_UNKNOWN ? test == (int)(op - OP_IS_TRUE) :
                                             test != (int)(op - OP_IS_NOT_TRUE);
        return DB_OK;
    }
    if (op == OP_IS_NULL || op == OP_IS_NOT_NULL) {
        out->type = DB_BOOLEAN;
        out->integer = (a->type == DB_NULL) == (op == OP_IS_NULL);
        return DB_OK;
    }
    if (op == OP_AND || op == OP_OR) {
        if (op == OP_AND && ((a->type != DB_NULL && !a->integer) ||
                              (b->type != DB_NULL && !b->integer))) {
            out->type = DB_BOOLEAN; out->integer = 0;
        } else if (op == OP_OR && ((a->type != DB_NULL && a->integer) ||
                                    (b->type != DB_NULL && b->integer))) {
            out->type = DB_BOOLEAN; out->integer = 1;
        } else if (a->type != DB_NULL && b->type != DB_NULL) {
            out->type = DB_BOOLEAN; out->integer = op == OP_AND;
        }
        return DB_OK;
    }
    if (a->type == DB_NULL || (op >= OP_ADD && b->type == DB_NULL)) return DB_OK;
    if (op == OP_NOT) {
        out->type = DB_BOOLEAN; out->integer = !a->integer;
    } else if (op == OP_NEG || op == OP_POS) {
        if (op == OP_NEG && a->integer == DB_INTEGER_MIN)
            return db_fail(db, DB_RANGE, offset, "INTEGER overflow");
        out->type = DB_INTEGER;
        out->integer = op == OP_NEG ? -a->integer : a->integer;
    } else if (op >= OP_EQ && op <= OP_GE) {
        comparison = db_compare_values(a, b);
        out->type = DB_BOOLEAN;
        switch (op) {
        case OP_EQ: out->integer = comparison == 0; break;
        case OP_NE: out->integer = comparison != 0; break;
        case OP_LT: out->integer = comparison < 0; break;
        case OP_LE: out->integer = comparison <= 0; break;
        case OP_GT: out->integer = comparison > 0; break;
        default: out->integer = comparison >= 0; break;
        }
    } else {
        out->type = DB_INTEGER;
        return arithmetic(db, op, a->integer, b->integer, offset, &out->integer);
    }
    return DB_OK;
}

db_status_t db_eval(db_stmt_t *stmt, const db_program_t *program,
                     const db_value_t *row, db_value_t *out)
{
    size_t i;
    size_t top;
    db_instruction_t *ins;
    db_parameter_t *parameter;
    db_value_t a;
    db_value_t b;
    db_value_t result;
    db_status_t status;
    top = 0;
    for (i = 0; i < ds_vec_size(&program->code); i++) {
        ins = (db_instruction_t *)ds_vec_at((ds_vec_t *)&program->code, i);
        if (ins->op == OP_LITERAL) result = ins->value;
        else if (ins->op == OP_COLUMN || ins->op == OP_GROUP) result = row[ins->index];
        else if (ins->op == OP_AGG) result = stmt->aggregate_values[ins->index];
        else if (ins->op == OP_PARAM) {
            parameter = (db_parameter_t *)ds_vec_at(&stmt->parameters, ins->index);
            result = parameter->value;
        } else {
            b = stmt->stack[--top];
            a = ins->op >= OP_ADD ? stmt->stack[--top] : b;
            status = db_apply(stmt->db, ins->op, &a, &b, ins->offset, &result);
            if (status != DB_OK) return status;
        }
        stmt->stack[top++] = result;
    }
    *out = stmt->stack[0];
    return DB_OK;
}
