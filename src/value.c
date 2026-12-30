#include "internal.h"
#include "jsonb.h"
#include <math.h>
#include <stddef.h>
#include <stdio.h>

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
        *out = kind == AGG_REGR_COUNT ? DB_BIGINT : DB_DOUBLE;
        return DB_OK;
    }
    if (DB_HYPOTHETICAL(kind)) {
        *out = kind <= AGG_HYPOTHETICAL_DENSE_RANK ? DB_BIGINT : DB_DOUBLE;
        return DB_OK;
    }
    if (kind == AGG_APPROX_COUNT_DISTINCT) {
        (void)result;
        *out = DB_INTEGER;
        return DB_OK;
    }
    if (DB_DOCUMENT_AGG(kind)) {
        if (result == DB_PAIR) return db_fail(db, DB_TYPE, offset, "invalid aggregate input");
        *out = kind == AGG_JSON_AGG || kind == AGG_JSON_OBJECT_AGG ? DB_TEXT : DB_JSONB;
        return DB_OK;
    }
    if (kind == AGG_ARRAY_AGG || kind == AGG_COLLECT) {
        if (db_is_collection(result) || result == DB_PAIR)
            return db_fail(db, DB_TYPE, offset, "a collection's elements cannot be collections");
        if (result == DB_RECORD)
            return db_fail_state(db, "0A000", DB_UNSUPPORTED, offset, "arrays of composite types are not supported");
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
    if ((kind == AGG_SUM || kind == AGG_AVG) && db_is_any_interval(result)) { *out = result; return DB_OK; }
    if ((kind == AGG_SUM || kind == AGG_AVG || kind >= AGG_VAR_POP) &&
        !accepts(result, DB_INTEGER) && !db_is_wide(result) && result != DB_DOUBLE)
        return db_fail(db, DB_TYPE, offset, "aggregate requires numeric input");
    if (kind >= AGG_VAR_POP) {
        /* Of exact values a DECIMAL, as PostgreSQL's numeric; of DOUBLEs
         * a DOUBLE. */
        *out = result == DB_DOUBLE ? DB_DOUBLE : DB_DECIMAL;
        return DB_OK;
    }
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
        result = DB_BIGINT;
    }
    if (kind == AGG_AVG) result = result == DB_DOUBLE ? DB_DOUBLE : DB_DECIMAL;
    /* SUM of BIGINTs is a DECIMAL, as PostgreSQL's sum of int8 is numeric:
     * it goes on past BIGINT's range (db_fold_value). */
    if (kind == AGG_SUM && result == DB_BIGINT) result = DB_DECIMAL;
    /* COUNT, and SUM of INTEGERs, are BIGINT, as PostgreSQL's count and
     * sum of int4. Their states fold as INTEGERs while in range and become
     * BIGINT past it (db_count_add); an INTEGER state reads as BIGINT. */
    if (kind == AGG_COUNT || (kind == AGG_SUM && !db_is_wide(result) && result != DB_DOUBLE))
        result = DB_BIGINT;
    *out = result;
    return DB_OK;
}

/* The bad character of a bytea's hexadecimal text, whole, for its error. */
static db_status_t bad_hex(db_t *db, const char *s, size_t left, size_t offset)
{
    char message[64];
    int c, length;
    c = (unsigned char)*s;
    length = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
    if ((size_t)length > left) length = (int)left;
    sprintf(message, "invalid hexadecimal digit: \"%.*s\"", length, s);
    return db_fail_state(db, "22023", DB_TYPE, offset, message);
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

db_status_t db_bytea_input(db_t *db, const char *s, size_t n, char *out, size_t *size, size_t offset)
{
    size_t i, k;
    k = 0;
    if (n >= 2 && s[0] == '\\' && s[1] == 'x') {
        for (i = 2; i < n; ) {
            int high, low;
            if (s[i] == ' ' || s[i] == '\n' || s[i] == '\t' || s[i] == '\r') { i++; continue; }
            high = hex_digit((unsigned char)s[i]);
            if (high < 0) return bad_hex(db, s + i, n - i, offset);
            if (i + 1 >= n)
                return db_fail_state(db, "22023", DB_TYPE, offset, "invalid hexadecimal data: odd number of digits");
            low = hex_digit((unsigned char)s[i + 1]);
            if (low < 0) return bad_hex(db, s + i + 1, n - i - 1, offset);
            out[k++] = (char)(high * 16 + low);
            i += 2;
        }
    } else {
        for (i = 0; i < n; ) {
            if (s[i] != '\\') { out[k++] = s[i++]; continue; }
            if (i + 1 < n && s[i + 1] == '\\') {
                out[k++] = '\\';
                i += 2;
            } else if (i + 3 < n && s[i + 1] >= '0' && s[i + 1] <= '3' && s[i + 2] >= '0' && s[i + 2] <= '7' &&
                       s[i + 3] >= '0' && s[i + 3] <= '7') {
                out[k++] = (char)((s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0'));
                i += 4;
            } else return db_fail_state(db, "22P02", DB_TYPE, offset, "invalid input syntax for type bytea");
        }
    }
    *size = k;
    return DB_OK;
}

/* 0x1F, 0o17, 0b101 and 1_000 (PostgreSQL 16's integer input, SQL:2023
 * T661 and T662): an INTEGER, a BIGINT, or past it a DECIMAL. */
static db_status_t special_integer(db_t *db, const char *at, size_t size, int negative, size_t offset,
                                   db_value_t *out)
{
    db_status_t status;
    long v;
    status = db_parse_number(db, at, size, negative, DB_BIGINT, offset, out);
    if (status == DB_RANGE) status = db_parse_number(db, at, size, negative, DB_DECIMAL, offset, out);
    if (status != DB_OK) return status;
    if (out->type == DB_BIGINT && db_value_long(out, &v) && v >= DB_INTEGER_MIN && v <= DB_INTEGER_MAX) {
        db_value_clear(out);
        out->type = DB_INTEGER;
        out->u.basic.integer = v;
    }
    return DB_OK;
}

/* A quoted string's value as type: a number reads as the literal it
 * spells, so '1.50' stays exact; other types as CAST reads text. */
db_status_t db_untyped_value(db_t *db, const db_value_t *text, int type, db_value_t *out, size_t offset)
{
    const char *at, *end, *c;
    db_column_t column;
    db_stmt_t *scratch;
    db_status_t status;
    memset(out, 0, sizeof(*out));
    at = text->u.basic.text.data;
    end = at + text->u.basic.text.size;
    /* A document, db_alloc'd as db_value_release frees it. */
    if (type == DB_JSONB) return db_jsonb_value(db, at, text->u.basic.text.size, offset, out);
    if (type == DB_BINARY) {
        /* bytea's text, as PostgreSQL reads a quoted string beside one;
         * db_alloc'd too. */
        char *bytes;
        size_t size;
        bytes = (char *)db_alloc(db, text->u.basic.text.size + 1);
        if (!bytes) return db_alloc_error(db);
        status = db_bytea_input(db, at, text->u.basic.text.size, bytes, &size, offset);
        if (status != DB_OK) {
            db_free(db, bytes);
            return status;
        }
        bytes[size] = '\0';
        out->type = DB_BINARY;
        out->u.basic.text.data = bytes;
        out->u.basic.text.size = size;
        return DB_OK;
    }
    if (db_is_numeric(type)) {
        int negative, dot, exponent, digits;
        while (at < end && (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r')) at++;
        while (end > at && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r')) end--;
        negative = at < end && *at == '-';
        if (at < end && (*at == '-' || *at == '+')) at++;
        if (type != DB_DOUBLE && end - at > 2 && at[0] == '0' && strchr("xXoObB", at[1]))
            return special_integer(db, at, (size_t)(end - at), negative, offset, out);
        if (type != DB_DOUBLE && memchr(at, '_', (size_t)(end - at))) {
            /* 1_000: an exact number, as PostgreSQL 16 reads one. */
            for (c = at; c < end && *c != '.' && *c != 'e' && *c != 'E'; c++) {}
            if (c == end) return special_integer(db, at, (size_t)(end - at), negative, offset, out);
            return db_parse_number(db, at, (size_t)(end - at), negative, DB_DECIMAL, offset, out);
        }
        dot = exponent = digits = 0;
        for (c = at; c < end; c++) {
            if (*c >= '0' && *c <= '9') digits++;
            else if (*c == '.' && !dot && !exponent) dot = 1;
            else if ((*c == 'e' || *c == 'E') && digits && !exponent) {
                exponent = 1;
                if (c + 1 < end && (c[1] == '+' || c[1] == '-')) c++;
                if (c + 1 == end) break;
            } else break;
        }
        if (c != end || !digits)
            return db_fail_state(db, "22P02", DB_TYPE, offset, "invalid input syntax for a number");
        if (exponent) {
            status = db_parse_double(db, at, (size_t)(end - at), offset, out);
            if (status == DB_OK && negative && out->u.real != 0.0) out->u.real = -out->u.real;
            return status;
        }
        if (!dot && digits <= 18) {
            long value;
            value = 0;
            for (c = at; c < end; c++) value = value * 10 + (*c - '0');
            if (negative) value = -value;
            out->type = DB_INTEGER;
            out->u.basic.integer = value;
            /* A BIGINT keeps its digits in the wide form. */
            if (value < DB_INTEGER_MIN || value > DB_INTEGER_MAX) db_widen(out, DB_BIGINT);
            return DB_OK;
        }
        return db_parse_number(db, at, (size_t)(end - at), negative, DB_DECIMAL, offset, out);
    }
    if (type == DB_BOOLEAN) {
        /* PostgreSQL's words: t, true, y, yes, on, 1 and f, false, n,
         * no, off, 0. */
        static const char *const words[] = {"t", "true", "y", "yes", "on", "1", "f", "false", "n", "no", "off", "0"};
        char word[8];
        size_t n, k;
        while (at < end && (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r')) at++;
        while (end > at && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r')) end--;
        n = (size_t)(end - at);
        if (n < sizeof(word)) {
            for (k = 0; k < n; k++) word[k] = (char)(at[k] >= 'A' && at[k] <= 'Z' ? at[k] + 32 : at[k]);
            word[n] = '\0';
            for (k = 0; k < sizeof(words) / sizeof(words[0]); k++)
                if (!strcmp(word, words[k])) {
                    out->type = DB_BOOLEAN;
                    out->u.basic.integer = k < 6;
                    return DB_OK;
                }
        }
    }
    memset(&column, 0, sizeof(column));
    column.type = type;
    if (db_zoneless(type) == DB_TIME || db_zoneless(type) == DB_TIMESTAMP) column.precision = 6;
    if (type == DB_INTERVAL) column.scale = 6;
    if (db_is_interval(type)) {
        /* A bare interval, reading '1 day 2 hours' as well, whole: the
         * column's own fields apply as the value is assigned. */
        column.scale = 6;
        column.precision = type == db_interval_class(DB_QUALIFIER(DB_FIELD_YEAR, DB_FIELD_MONTH)) ?
                           DB_QUALIFIER(DB_FIELD_YEAR, DB_FIELD_MONTH) : DB_QUALIFIER(DB_FIELD_DAY, DB_FIELD_SECOND);
    }
    status = db_statement_new(db, &scratch);
    if (status != DB_OK) return status;
    status = db_convert_value(scratch, &column, text, out);
    if ((status == DB_TYPE || status == DB_RANGE) && db_zoneless(type) == DB_TIMESTAMP) {
        /* '2024-01-01' as a TIMESTAMP: its midnight, as PostgreSQL reads it. */
        db_column_t day;
        db_value_t date;
        memset(&day, 0, sizeof(day));
        day.type = DB_DATE;
        db_value_clear(&date);
        if (db_convert_value(scratch, &day, text, &date) == DB_OK) {
            db_clear_error(db);
            status = db_convert_value(scratch, &column, &date, out);
        }
    }
    db_finalize(scratch);
    if (status != DB_OK) db->error.offset = offset;
    return status;
}

static int coercible(int type)
{
    return db_is_numeric(type) || type == DB_BOOLEAN || db_is_temporal(type) || db_is_any_interval(type) ||
           db_is_array(type) || type == DB_JSONB || type == DB_BINARY;
}

/* Whether the code at root is a quoted string with no type. */
static int untyped_at(const db_program_t *program, size_t root)
{
    const db_instruction_t *ins;
    if (root >= ds_vec_size(&program->code)) return 0;
    ins = (const db_instruction_t *)ds_vec_at((ds_vec_t *)&program->code, root);
    return ins->op == OP_LITERAL && ins->index == DB_UNTYPED_LITERAL && ins->value.type == DB_TEXT;
}

/* An operand of || that makes it JSONB's: a document, or what reads as
 * one (an untyped string, a parameter, NULL). */
static int jsonb_operand(const db_program_t *program, const db_value_t *slot)
{
    int type;
    type = (int)slot->u.basic.integer;
    return type == DB_JSONB || type == DB_UNKNOWN || type == DB_NULL ||
           (type == DB_TEXT && untyped_at(program, slot->u.basic.text.size));
}

/* Preparing (no values bound): a parameter beside an operand of a known
 * type wants that type, as a quoted string there would take it. */
static void parameter_wants(db_stmt_t *stmt, const db_program_t *program, size_t root, int type)
{
    const db_instruction_t *ins;
    db_parameter_t *parameter;
    if (type == DB_NULL || type == DB_UNKNOWN || type == DB_PAIR || stmt->function_count ||
        root >= ds_vec_size(&program->code))
        return;
    ins = (const db_instruction_t *)ds_vec_at((ds_vec_t *)&program->code, root);
    if (ins->op != OP_PARAM || ins->index >= ds_vec_size(&stmt->parameters)) return;
    parameter = (db_parameter_t *)ds_vec_at(&stmt->parameters, ins->index);
    if (parameter->wanted == DB_NULL) parameter->wanted = type;
}

/* The type PostgreSQL reads an untyped string as beside a datetime or an
 * interval in arithmetic (the string on the right when right is set):
 * the datetime's own type for a subtraction or before TIME's or a
 * timestamp's +; an interval beside them otherwise and beside an
 * interval; a number for an interval's * and /. DB_NULL when none is
 * (DATE + '...' is ambiguous in PostgreSQL). */
static int untyped_beside(db_stmt_t *stmt, db_op_t op, int other, int right)
{
    int interval;
    interval = stmt->db->settings[DB_SETTING_INTERVAL_MODEL] ? DB_INTERVAL : DB_INTERVAL_DT;
    if (db_is_any_interval(other)) {
        if (op == OP_ADD || op == OP_SUB) return other;
        if (op == OP_MUL || (op == OP_DIV && right)) return DB_DOUBLE;
        return DB_NULL;
    }
    if (!db_is_temporal(other)) return DB_NULL;
    if (op == OP_SUB) return other;
    if (op != OP_ADD || other == DB_DATE) return DB_NULL;
    stmt->resolves = 1;
    stmt->resolution_serial = stmt->db->resolution_serial;
    return interval;
}

/* The untyped string at root read as type, in place; *slot its type. */
static db_status_t coerce_at(db_stmt_t *stmt, db_program_t *program, size_t root, int type, int *slot)
{
    db_instruction_t *ins;
    db_value_t typed;
    db_status_t status;
    ins = (db_instruction_t *)ds_vec_at(&program->code, root);
    if (db_is_array(type)) {
        /* '{1,2}' beside an array: PostgreSQL's array text. */
        db_column_t column;
        memset(&column, 0, sizeof(column));
        column.type = type;
        status = db_collection_literal(stmt, &column, ins->value.u.basic.text.data, ins->value.u.basic.text.size,
                                       &typed);
        if (status == DB_OK && typed.u.basic.text.data) {
            /* The constant outlives the execution's scratch text. */
            char *kept;
            kept = db_arena_copy(stmt, typed.u.basic.text.data, typed.u.basic.text.size);
            if (!kept) return db_alloc_error(stmt->db);
            typed.u.basic.text.data = kept;
        }
    } else {
        status = db_untyped_value(stmt->db, &ins->value, type, &typed, ins->offset);
        if (status == DB_OK && (typed.type == DB_JSONB || typed.type == DB_BINARY)) {
            /* The document or octets, a constant of the plan, in its arena. */
            char *kept;
            kept = db_arena_copy(stmt, typed.u.basic.text.data, typed.u.basic.text.size);
            db_free(stmt->db, (void *)typed.u.basic.text.data);
            if (!kept) return db_alloc_error(stmt->db);
            typed.u.basic.text.data = kept;
        }
    }
    if (status != DB_OK) return status;
    ins->value = typed;
    /* Still of the type it met when the program is checked again. */
    ins->index = DB_COERCED_LITERAL;
    ins->result_type = typed.type;
    *slot = typed.type;
    return DB_OK;
}

int db_program_untyped(const db_program_t *program)
{
    return ds_vec_size((ds_vec_t *)&program->code) == 1 && untyped_at(program, 0);
}

int db_coerce_untyped(db_stmt_t *stmt, db_program_t *program, int type)
{
    int slot;
    if (!db_program_untyped(program) || !coercible(type)) return 0;
    if (coerce_at(stmt, program, 0, type, &slot) != DB_OK) return -1;
    program->type = slot;
    return 1;
}

/* An untyped string beside a value of a PostgreSQL type kept as text (a
 * mark of db_small_pg): read as that type, as PostgreSQL's unknown
 * literal is, so it compares as one (22P02 if it is none). json has no
 * comparisons and stays as it is. */
static db_status_t pg_literal(db_stmt_t *stmt, db_program_t *program, size_t root, int pg)
{
    db_instruction_t *ins;
    char normal[DB_PG_TEXT], *kept, *grown;
    size_t n;
    db_status_t status;
    if (!pg || pg == DB_PG_JSON || !untyped_at(program, root)) return DB_OK;
    ins = (db_instruction_t *)ds_vec_at(&program->code, root);
    status = db_pg_normal(stmt->db, pg, &ins->value.u.basic.text, ins->offset, normal, &n, &grown);
    if (status != DB_OK) return status;
    if (n != DB_NONE) {
        kept = db_arena_copy(stmt, grown ? grown : normal, n);
        db_free(stmt->db, grown);
        if (!kept) return db_alloc_error(stmt->db);
        kept[n] = '\0';
        ins->value.u.basic.text.data = kept;
        ins->value.u.basic.text.size = n;
    }
    ins->index = DB_COERCED_LITERAL;
    return DB_OK;
}

/* The range or multirange kind (DB_PG_*RANGE, DB_PG_*MULTIRANGE) a type
 * stack entry is, or 0. */
static int stack_range(const db_value_t *slot)
{
    int pg;
    pg = db_small_pg(slot->zone);
    return (int)slot->u.basic.integer == DB_TEXT && db_pg_ranged(pg) ? pg : 0;
}

/* PostgreSQL's range operators and functions where an operand is a range
 * (a string beside one reads as one): @>, <@ (of a range or an element),
 * &&, <<, >>, +, *, -, lower and upper become range.c's functions, which
 * the parser's &<, &> and -|- and the named functions are already; each
 * keeps its range's kind in value.zone. */
static db_status_t range_operator(db_stmt_t *stmt, db_program_t *program, db_instruction_t *ins, size_t first,
                                  size_t arity)
{
    db_value_t *x;
    int left, right, kind, code;
    size_t k;
    db_status_t status;
    x = stmt->stack + first;
    left = stack_range(&x[0]);
    right = arity > 1 ? stack_range(&x[1]) : 0;
    kind = left ? left : right;
    if (ins->op == OP_CONTRIB && arity == 1 && ((int)ins->value.u.basic.integer == CONTRIB_RANGE_AGG ||
                                                (int)ins->value.u.basic.integer == CONTRIB_RANGE_INTERSECT_AGG)) {
        /* range_agg's end: of array_agg's ranges or multiranges. */
        kind = db_small_pg(x[0].zone);
        if (db_pg_ranged(kind)) ins->value.zone = (short)kind;
        return DB_OK;
    }
    if (!kind) return DB_OK;
    code = 0;
    switch (ins->op) {
    case OP_JSONB_CONTAINS:
        code = right || !left || ((int)x[1].u.basic.integer == DB_TEXT && untyped_at(program, x[1].u.basic.text.size)) ?
               CONTRIB_RANGE_CONTAINS : CONTRIB_RANGE_CONTAINS_ELEM;
        break;
    case OP_JSONB_CONTAINED:
        code = left || !right || ((int)x[0].u.basic.integer == DB_TEXT && untyped_at(program, x[0].u.basic.text.size)) ?
               CONTRIB_RANGE_CONTAINED : CONTRIB_ELEM_CONTAINED;
        break;
    case OP_ARRAY_OVERLAP: code = CONTRIB_RANGE_OVERLAPS; break;
    case OP_SHIFT_LEFT: code = CONTRIB_RANGE_BEFORE; break;
    case OP_SHIFT_RIGHT: code = CONTRIB_RANGE_AFTER; break;
    case OP_ADD: case OP_MUL: case OP_SUB:
        /* Two ranges, or a range and a string. */
        if (arity != 2) return DB_OK;
        for (k = 0; k < 2; k++)
            if (!stack_range(&x[k]) &&
                !((int)x[k].u.basic.integer == DB_TEXT && untyped_at(program, x[k].u.basic.text.size)))
                return DB_OK;
        code = ins->op == OP_ADD ? CONTRIB_RANGE_UNION :
               ins->op == OP_MUL ? CONTRIB_RANGE_INTERSECT : CONTRIB_RANGE_MINUS;
        break;
    case OP_LOWER: code = CONTRIB_RANGE_LOWER; break;
    case OP_UPPER: code = CONTRIB_RANGE_UPPER; break;
    case OP_CARDINALITY: case OP_ELEMENT_AT: case OP_ELEMENT_OR_NULL:
        /* A multirange's ranges, counted or the n-th (UNNEST's). */
        if (!db_pg_multirange(left)) return DB_OK;
        code = ins->op == OP_CARDINALITY ? CONTRIB_MULTIRANGE_COUNT : CONTRIB_MULTIRANGE_AT;
        break;
    case OP_CONTRIB:
        code = (int)ins->value.u.basic.integer;
        if (code < CONTRIB_RANGE_CONTAINS || code > CONTRIB_RANGE_LAST ||
            (code >= CONTRIB_INT4MULTIRANGE && code <= CONTRIB_TSTZMULTIRANGE))
            return DB_OK;
        break;
    default:
        return DB_OK;
    }
    if (code == CONTRIB_MULTIRANGE_AT || (code == CONTRIB_RANGE_MERGE && arity == 2)) {
        if (arity != 2 || !left) return DB_OK;
    } else if (code == CONTRIB_RANGE_LOWER || code == CONTRIB_RANGE_UPPER || code >= CONTRIB_RANGE_ISEMPTY ||
               (code == CONTRIB_RANGE_MERGE && arity == 1)) {
        if (arity != 1 || !left) return DB_OK;
    } else if (arity != 2) return DB_OK;
    /* The strings beside it are ranges of its kind, but an element's. */
    for (k = 0; k < arity; k++) {
        if ((code == CONTRIB_RANGE_CONTAINS_ELEM && k == 1) || (code == CONTRIB_ELEM_CONTAINED && k == 0) ||
            (code == CONTRIB_MULTIRANGE_AT && k == 1))
            continue;
        if ((int)x[k].u.basic.integer == DB_TEXT) {
            status = pg_literal(stmt, program, x[k].u.basic.text.size, kind);
            if (status != DB_OK) return status;
        }
    }
    db_value_clear(&ins->value);
    ins->op = OP_CONTRIB;
    ins->index = arity;
    ins->value.u.basic.integer = code;
    ins->value.zone = (short)kind;
    return DB_OK;
}

/* A CASE's operand i of n that is one of its results (THEN or ELSE). */
static int case_result(db_op_t op, size_t i, size_t n)
{
    if (op == OP_CASE) return i % 2 == 1 || i == n - 1;
    return i > 0 && (i % 2 == 0 || i == n - 1);
}

/* A variadic operator's operands, on the stack from first: IN, BETWEEN,
 * COALESCE, NULLIF, GREATEST, LEAST and the ARRAY and MULTISET
 * constructors read untyped strings as the type of their first typed
 * operand (the tested value, for IN and BETWEEN). */
static db_status_t coerce_operands(db_stmt_t *stmt, db_program_t *program, const db_instruction_t *ins,
                                   size_t first)
{
    size_t k, n;
    int anchor, type;
    db_status_t status;
    if (ins->op == OP_CALL && ins->value.u.call) {
        /* An SQL-invoked function's argument: an untyped string is its
         * parameter's type, as in PostgreSQL, and a parameter there wants
         * it; the overload is the one the typed arguments choose. */
        const db_call_t *call;
        db_value_t kinds[DB_MAX_COLUMNS];
        call = ins->value.u.call;
        if (call->first_overload && call->first_overload->overload) {
            /* A string's overload first (PostgreSQL's preferred category
             * for unknown), then any the strings could be read as. */
            const db_call_t *text;
            text = db_overload(call, &stmt->stack[first]);
            for (k = 0; !text && k < ins->index && k < DB_MAX_COLUMNS; k++) {
                kinds[k] = stmt->stack[first + k];
                if ((int)kinds[k].u.basic.integer == DB_TEXT && untyped_at(program, kinds[k].u.basic.text.size))
                    kinds[k].u.basic.integer = DB_UNKNOWN;
            }
            call = text ? text : db_overload(call, kinds);
            if (!call) return DB_OK;
        }
        for (k = 0; k < ins->index && k < call->count; k++) {
            size_t root;
            int wanted;
            wanted = (int)call->types[k].type;
            type = (int)stmt->stack[first + k].u.basic.integer;
            root = stmt->stack[first + k].u.basic.text.size;
            if (type == DB_UNKNOWN) parameter_wants(stmt, program, root, wanted);
            else if (type == DB_TEXT && wanted != DB_TEXT && coercible(wanted) && untyped_at(program, root)) {
                int slot;
                status = coerce_at(stmt, program, root, wanted, &slot);
                if (status != DB_OK) return status;
                stmt->stack[first + k].u.basic.integer = slot;
            }
        }
        return DB_OK;
    }
    if (ins->op == OP_POPULATE && ins->index == 2) {
        /* jsonb_populate_record's document: an untyped string read as a
         * jsonb one, a parameter wanting one (json_populate_record's
         * keeps its string, json text). */
        size_t root;
        int wanted;
        wanted = ins->value.zone == 1 ? DB_JSONB : DB_TEXT;
        type = (int)stmt->stack[first + 1].u.basic.integer;
        root = stmt->stack[first + 1].u.basic.text.size;
        if (type == DB_UNKNOWN) parameter_wants(stmt, program, root, wanted);
        else if (type == DB_TEXT && wanted == DB_JSONB && untyped_at(program, root)) {
            int slot;
            status = coerce_at(stmt, program, root, wanted, &slot);
            if (status != DB_OK) return status;
            stmt->stack[first + 1].u.basic.integer = slot;
        }
        return DB_OK;
    }
    if (DB_JSONB_OP(ins->op) || ins->op == OP_JSON_OBJECT_ARRAYS) {
        /* Documents and paths where JSONB's operators take them: an
         * untyped string read as one, a parameter wanting one (and
         * json_object's text[]). */
        for (k = 0; k < ins->index; k++) {
            size_t root;
            int wanted;
            wanted = db_jsonb_argument(ins->op, k);
            type = (int)stmt->stack[first + k].u.basic.integer;
            root = stmt->stack[first + k].u.basic.text.size;
            if (wanted == DB_NULL) continue;
            if (type == DB_UNKNOWN) parameter_wants(stmt, program, root, wanted);
            else if (type == DB_TEXT && untyped_at(program, root)) {
                int slot;
                status = coerce_at(stmt, program, root, wanted, &slot);
                if (status != DB_OK) return status;
                stmt->stack[first + k].u.basic.integer = slot;
            }
        }
        return DB_OK;
    }
    if (ins->op >= OP_ST_GEOMFROMTEXT && ins->op <= OP_MBR_EQUALS) {
        for (k = 0; k < ins->index; k++)
            if ((int)stmt->stack[first + k].u.basic.integer == DB_UNKNOWN)
                parameter_wants(stmt, program, stmt->stack[first + k].u.basic.text.size,
                                db_spatial_argument(ins->op, k));
        return DB_OK;
    }
    if (ins->op == OP_JUSTIFY_HOURS || ins->op == OP_JUSTIFY_DAYS || ins->op == OP_JUSTIFY_INTERVAL ||
        ins->op == OP_AGE || ins->op == OP_MYSQL_WEEK || ins->op == OP_MYSQL_YEARWEEK || ins->op == OP_DATEPART ||
        ins->op == OP_DATENAME || ins->op == OP_MYSQL_DATE_ADD) {
        /* PostgreSQL's interval functions: an untyped string is an
         * interval, or (age's) a timestamptz; a parameter wants one.
         * MySQL's WEEK, DATE_ADD and SQL Server's DATEPART read one as a
         * timestamp. */
        for (k = 0; k < ins->index; k++) {
            size_t root;
            int wanted;
            wanted = ins->op == OP_AGE ? DB_TIMESTAMP_TZ :
                     ins->op == OP_MYSQL_DATE_ADD ? (k ? DB_INTERVAL : DB_TIMESTAMP) :
                     ins->op >= OP_MYSQL_WEEK ? (k ? DB_INTEGER : DB_TIMESTAMP) : DB_INTERVAL;
            type = (int)stmt->stack[first + k].u.basic.integer;
            root = stmt->stack[first + k].u.basic.text.size;
            if (type == DB_UNKNOWN) parameter_wants(stmt, program, root, wanted);
            else if (type == DB_TEXT && untyped_at(program, root)) {
                int slot;
                status = coerce_at(stmt, program, root, wanted, &slot);
                if (status != DB_OK) return status;
                stmt->stack[first + k].u.basic.integer = slot;
            }
        }
        return DB_OK;
    }
    if ((ins->op == OP_ARRAY_CONTAINS || ins->op == OP_ARRAY_CONTAINED || ins->op == OP_ARRAY_OVERLAP) &&
        ins->index == 2) {
        /* An untyped string beside an array is that array's text
         * ('{a,b}'), a parameter there wants it. */
        for (k = 0; k < 2; k++) {
            size_t root;
            int other;
            other = (int)stmt->stack[first + 1 - k].u.basic.integer;
            type = (int)stmt->stack[first + k].u.basic.integer;
            root = stmt->stack[first + k].u.basic.text.size;
            if (!db_is_array(other)) continue;
            if (type == DB_UNKNOWN) parameter_wants(stmt, program, root, other);
            else if (type == DB_TEXT && untyped_at(program, root)) {
                int slot;
                status = coerce_at(stmt, program, root, other, &slot);
                if (status != DB_OK) return status;
                stmt->stack[first + k].u.basic.integer = slot;
            }
        }
        return DB_OK;
    }
    if ((ins->op == OP_ANY_ARRAY || ins->op == OP_ALL_ARRAY) && ins->index == 2) {
        /* x op ANY ('{...}'): PostgreSQL's array text of x's type (an
         * untyped x is text), and a parameter there wants that array.
         * Other strings stay an int2vector's numbers ("1 2"). */
        size_t root;
        int left;
        left = (int)stmt->stack[first].u.basic.integer;
        type = (int)stmt->stack[first + 1].u.basic.integer;
        root = stmt->stack[first + 1].u.basic.text.size;
        if (left == DB_NULL || left == DB_UNKNOWN || left == DB_PAIR || db_is_collection(left)) return DB_OK;
        if (type == DB_UNKNOWN) parameter_wants(stmt, program, root, DB_ARRAY + left);
        else if (type == DB_TEXT && untyped_at(program, root)) {
            const db_instruction_t *literal;
            const char *t;
            size_t n;
            int slot;
            literal = (const db_instruction_t *)ds_vec_at(&program->code, root);
            t = literal->value.u.basic.text.data;
            n = literal->value.u.basic.text.size;
            while (n && (*t == ' ' || *t == '\t' || *t == '\n' || *t == '\r')) {
                t++;
                n--;
            }
            if (!n || (*t != '{' && *t != '[')) return DB_OK;
            status = coerce_at(stmt, program, root, DB_ARRAY + left, &slot);
            if (status != DB_OK) return status;
            stmt->stack[first + 1].u.basic.integer = slot;
        }
        return DB_OK;
    }
    if (ins->op == OP_SIMPLE_CASE) {
        /* An untyped string a simple CASE compares its operand with reads
         * as the operand's type (CASE flag WHEN 't', as PostgreSQL). */
        type = (int)stmt->stack[first].u.basic.integer;
        if (coercible(type) && !untyped_at(program, stmt->stack[first].u.basic.text.size))
            for (k = 1; k + 1 < ins->index; k += 2) {
                if ((int)stmt->stack[first + k].u.basic.integer == DB_TEXT &&
                    untyped_at(program, stmt->stack[first + k].u.basic.text.size)) {
                    int slot;
                    status = coerce_at(stmt, program, stmt->stack[first + k].u.basic.text.size, type, &slot);
                    if (status != DB_OK) return status;
                    stmt->stack[first + k].u.basic.integer = slot;
                }
            }
    }
    if ((ins->op == OP_MOD || (ins->op >= OP_BITAND && ins->op <= OP_SHIFT_RIGHT && ins->op != OP_BITNOT)) &&
        ins->index == 2) {
        /* MOD, &, |, #, << and >>: a quoted string beside an integer reads
         * as one, as PostgreSQL's unknown literal does (a shift's operands
         * as INTEGER). */
        for (k = 0; k < 2; k++) {
            int slot;
            type = (int)stmt->stack[first + 1 - k].u.basic.integer;
            if ((type != DB_INTEGER && type != DB_BIGINT) || (int)stmt->stack[first + k].u.basic.integer != DB_TEXT ||
                !untyped_at(program, stmt->stack[first + k].u.basic.text.size))
                continue;
            if (ins->op == OP_SHIFT_LEFT || ins->op == OP_SHIFT_RIGHT) type = DB_INTEGER;
            status = coerce_at(stmt, program, stmt->stack[first + k].u.basic.text.size, type, &slot);
            if (status != DB_OK) return status;
            stmt->stack[first + k].u.basic.integer = slot;
        }
        return DB_OK;
    }
    if (ins->op == OP_CASE || ins->op == OP_SIMPLE_CASE || ins->op == OP_EXTENDED_CASE) {
        /* CASE's results: an untyped string beside a result of a type a
         * string converts to reads as that type, as PostgreSQL's unknown
         * literal does. */
        n = ins->index;
        anchor = DB_NULL;
        for (k = 0; k < n && anchor == DB_NULL; k++) {
            if (!case_result(ins->op, k, n)) continue;
            type = (int)stmt->stack[first + k].u.basic.integer;
            if (untyped_at(program, stmt->stack[first + k].u.basic.text.size)) continue;
            if (type == DB_TEXT) break;
            if (coercible(type) && !db_is_array(type)) anchor = type;
        }
        for (k = 0; anchor != DB_NULL && k < n; k++) {
            if (!case_result(ins->op, k, n)) continue;
            type = (int)stmt->stack[first + k].u.basic.integer;
            if (type == DB_TEXT && untyped_at(program, stmt->stack[first + k].u.basic.text.size)) {
                int slot;
                status = coerce_at(stmt, program, stmt->stack[first + k].u.basic.text.size, anchor, &slot);
                if (status != DB_OK) return status;
                stmt->stack[first + k].u.basic.integer = slot;
            }
        }
    }
    if (ins->op == OP_CASE || ins->op == OP_SIMPLE_CASE) {
        /* CASE's results: an untyped string beside an array result reads
         * as PostgreSQL's array text ('{}'), as the result's type. */
        size_t start;
        start = ins->op == OP_SIMPLE_CASE ? 1 : 0;
        n = ins->index;
        anchor = DB_NULL;
        for (k = start; k < n && anchor == DB_NULL; k++) {
            if (k != n - 1 && (k - start) % 2 == 0) continue;
            type = (int)stmt->stack[first + k].u.basic.integer;
            if (db_is_array(type) && !untyped_at(program, stmt->stack[first + k].u.basic.text.size)) anchor = type;
        }
        if (anchor == DB_NULL) return DB_OK;
        for (k = start; k < n; k++) {
            if (k != n - 1 && (k - start) % 2 == 0) continue;
            type = (int)stmt->stack[first + k].u.basic.integer;
            if (type == DB_TEXT && untyped_at(program, stmt->stack[first + k].u.basic.text.size)) {
                int slot;
                status = coerce_at(stmt, program, stmt->stack[first + k].u.basic.text.size, anchor, &slot);
                if (status != DB_OK) return status;
                stmt->stack[first + k].u.basic.integer = slot;
            }
        }
        return DB_OK;
    }
    if (ins->op != OP_IN && ins->op != OP_BETWEEN && ins->op != OP_BETWEEN_SYMMETRIC && ins->op != OP_COALESCE &&
        ins->op != OP_NULLIF && ins->op != OP_GREATEST && ins->op != OP_LEAST && ins->op != OP_ANY_VALUES &&
        ins->op != OP_ALL_VALUES && ins->op != OP_ARRAY && ins->op != OP_MULTISET)
        return DB_OK;
    n = ins->index;
    anchor = DB_NULL;
    for (k = 0; k < n && anchor == DB_NULL; k++) {
        type = (int)stmt->stack[first + k].u.basic.integer;
        if (coercible(type) && !untyped_at(program, stmt->stack[first + k].u.basic.text.size)) anchor = type;
        else if (type == DB_TEXT && !untyped_at(program, stmt->stack[first + k].u.basic.text.size)) {
            /* Strings beside a uuid or an address read as one. */
            int pg;
            pg = db_small_pg(stmt->stack[first + k].zone);
            for (k = 0; pg && k < n; k++)
                if ((int)stmt->stack[first + k].u.basic.integer == DB_TEXT) {
                    status = pg_literal(stmt, program, stmt->stack[first + k].u.basic.text.size, pg);
                    if (status != DB_OK) return status;
                }
            return DB_OK;
        }
    }
    if (anchor == DB_NULL) return DB_OK;
    for (k = 0; k < n; k++)
        if ((int)stmt->stack[first + k].u.basic.integer == DB_UNKNOWN)
            parameter_wants(stmt, program, stmt->stack[first + k].u.basic.text.size, anchor);
    for (k = 0; k < n; k++) {
        type = (int)stmt->stack[first + k].u.basic.integer;
        if (type == DB_TEXT && untyped_at(program, stmt->stack[first + k].u.basic.text.size)) {
            int slot;
            status = coerce_at(stmt, program, stmt->stack[first + k].u.basic.text.size, anchor, &slot);
            if (status != DB_OK) return status;
            stmt->stack[first + k].u.basic.integer = slot;
        }
    }
    return DB_OK;
}

int db_small_meet(int a, int b)
{
    if (a == DB_SMALL_ANY) return b;
    if (b == DB_SMALL_ANY) return a;
    return a == b ? a : DB_SMALL_NO;
}

/* Aggregates of SMALLINTs that are SMALLINT, as PostgreSQL's. */
static int small_aggregate(db_aggregate_kind_t kind)
{
    return kind == AGG_MIN || kind == AGG_MAX || (kind >= AGG_BIT_AND && kind <= AGG_BIT_XOR) ||
           kind == AGG_PERCENTILE_DISC || kind == AGG_MODE || kind == AGG_ARRAY_AGG;
}

/* A column's mark (DB_SMALL_*) for a result of the type: SMALLINT for an
 * INTEGER column of it, a PostgreSQL type for a TEXT column of one. */
static int column_small(const db_column_t *c, int result)
{
    if (!c || (int)c->type != result) return DB_SMALL_NO;
    if (c->pg_type) return DB_SMALL_PG + c->pg_type;
    return c->smallint ? DB_SMALL_YES : DB_SMALL_NO;
}

/* What a program's or a derived column's mark gives an operand: what it
 * adapts to is not known here. */
static int known_small(int small)
{
    return small == DB_SMALL_ANY ? DB_SMALL_NO : small;
}

/* Whether ins, whose operands are on the type stack from first, gives a
 * SMALLINT (DB_SMALL_*) of its INTEGER type result. PostgreSQL's int2
 * operators and functions keep SMALLINT; a column, cast, parameter,
 * subquery or function call of the type is one; aggregates and windows
 * that return their argument keep it; and CASE, COALESCE, GREATEST,
 * LEAST and ARRAY are SMALLINT when all their results are or adapt. A
 * TEXT result of a PostgreSQL type (uuid, json, an address) is followed
 * the same way, from its columns, casts and functions. */
static int result_small(db_stmt_t *s, const db_instruction_t *ins, size_t first, size_t arity, int result)
{
    const db_value_t *x;
    size_t k;
    int small;
    x = s->stack + first;
    if (ins->op == OP_LITERAL)
        return ins->value.type == DB_NULL || ins->index == DB_UNTYPED_LITERAL || ins->index == DB_COERCED_LITERAL ?
               DB_SMALL_ANY : DB_SMALL_NO;
    if (result == DB_NULL) return DB_SMALL_ANY;
    if (result != DB_INTEGER && result != DB_ARRAY + DB_INTEGER && result != DB_TEXT && result != DB_ARRAY + DB_TEXT)
        return DB_SMALL_NO;
    switch (ins->op) {
    case OP_COLUMN:
        return column_small(db_slot_column(s, ins->index), result);
    case OP_CAST: case OP_TRY_CAST: case OP_JSON_VALUE:
        if (ins->value.u.cast.pg_type) return DB_SMALL_PG + ins->value.u.cast.pg_type;
        return ins->value.u.cast.smallint != 0;
    case OP_JSON_IN: case OP_TO_JSON: case OP_ROW_TO_JSON: case OP_JSON_BUILD_OBJECT: case OP_JSON_BUILD_ARRAY:
    case OP_JSON_OBJECT_ARRAYS:
    /* The reads of a json value that give its parts (jsonb_sql.c). */
    case OP_JSONB_GET: case OP_JSONB_PATH: case OP_JSONB_EXTRACT_PATH: case OP_JSONB_STRIP_NULLS:
    case OP_JSONB_ITEM_VALUE:
        return result == DB_TEXT ? DB_SMALL_PG + DB_PG_JSON : DB_SMALL_NO;
    case OP_UUID:
        return result == DB_TEXT ? DB_SMALL_PG + DB_PG_UUID : DB_SMALL_NO;
    case OP_CONTRIB:
        return result == DB_TEXT ? db_contrib_small((int)ins->value.u.basic.integer, x, arity) : DB_SMALL_NO;
    case OP_PARAM:
        if (!s->function_count) return DB_SMALL_NO;
        return column_small(&s->function_types[ins->index], result);
    case OP_VARIABLE:
        /* A routine's variable of the type. */
        if (ins->value.u.variable.type != result) return DB_SMALL_NO;
        if (ins->value.u.variable.pg_type) return DB_SMALL_PG + ins->value.u.variable.pg_type;
        return ins->value.u.variable.smallint ? DB_SMALL_YES : DB_SMALL_NO;
    case OP_GROUP:
        return known_small(((db_group_key_t *)ds_vec_at(&s->groups, ins->index))->program->small);
    case OP_SLOT: case OP_OUTPUT:
        return known_small(ins->value.u.program->small);
    case OP_OUTER:
        return ((const db_outer_ref_t *)ds_vec_at(&s->outer_refs, ins->index))->small;
    case OP_SET_FIELD:
        return s->compound && ins->index < s->compound->width ? known_small(s->compound->smallints[ins->index]) :
               DB_SMALL_NO;
    case OP_AGG: {
        const db_aggregate_t *a;
        a = (const db_aggregate_t *)ds_vec_at(&s->aggregates, ins->index);
        if (a->kind == AGG_JSON_AGG || a->kind == AGG_JSON_OBJECT_AGG) return DB_SMALL_PG + DB_PG_JSON;
        return small_aggregate(a->kind) && a->argument ? known_small(a->argument->small) : DB_SMALL_NO;
    }
    case OP_WINDOW: {
        const db_window_t *w;
        w = ins->value.u.window;
        if (w && w->fn == WIN_AGGREGATE && (w->aggregate == AGG_JSON_AGG || w->aggregate == AGG_JSON_OBJECT_AGG))
            return DB_SMALL_PG + DB_PG_JSON;
        if (!w || !w->arg_count || !w->args[0]) return DB_SMALL_NO;
        small = known_small(w->args[0]->small);
        if (small == DB_SMALL_NO) return DB_SMALL_NO;
        if (w->fn == WIN_LAG || w->fn == WIN_LEAD)
            return w->arg_count < 3 || db_small_meet(small, w->args[2]->small) == small ? small : DB_SMALL_NO;
        return w->fn == WIN_FIRST_VALUE || w->fn == WIN_LAST_VALUE || w->fn == WIN_NTH_VALUE ||
               w->fn == WIN_LOCF || (w->fn == WIN_AGGREGATE && small_aggregate(w->aggregate)) ? small : DB_SMALL_NO;
    }
    case OP_SUBQUERY:
        if (ins->value.u.query->kind != SOURCE_SCALAR || ins->value.u.query->row_width) return DB_SMALL_NO;
        return column_small((const db_column_t *)ds_vec_at(&ins->value.u.query->table->columns,
                                                           ins->value.u.query->field), result);
    case OP_CALL:
        return column_small(&ins->value.u.call->result, result);
    case OP_NULLIF:
        /* The first operand's, a NULL's the other's. */
        return arity == 2 && x[0].zone == DB_SMALL_ANY ? x[1].zone : arity ? x[0].zone : DB_SMALL_NO;
    case OP_SHIFT_LEFT: case OP_SHIFT_RIGHT:
        /* What it shifts: its count is any INTEGER, and a quoted string or
         * NULL shifted is an INTEGER, as PostgreSQL resolves it. */
        return arity && x[0].zone == DB_SMALL_YES;
    case OP_NEG: case OP_POS: case OP_ABS: case OP_BITNOT:
        return arity ? x[0].zone : DB_SMALL_NO;
    case OP_COLLATE:
        /* A column's collation over it (a range's, say) keeps its type. */
        return arity ? x[0].zone : DB_SMALL_NO;
    case OP_ELEMENT_AT: case OP_ELEMENT_OR_NULL:
        /* An array's element is of the array's type. */
        return arity && db_is_collection((int)x[0].u.basic.integer) ? x[0].zone : DB_SMALL_NO;
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_REM:
    case OP_MOD: case OP_BITAND: case OP_BITOR: case OP_BITXOR:
    case OP_COALESCE: case OP_GREATEST: case OP_LEAST: case OP_ARRAY:
        small = DB_SMALL_ANY;
        for (k = 0; k < arity; k++) small = db_small_meet(small, x[k].zone);
        return small;
    case OP_CASE: case OP_SIMPLE_CASE: case OP_EXTENDED_CASE:
        small = DB_SMALL_ANY;
        for (k = 0; k < arity; k++)
            if (case_result(ins->op, k, arity)) small = db_small_meet(small, x[k].zone);
        return small;
    default:
        return DB_SMALL_NO;
    }
}

/* The json and jsonb builders' operands of type json (jsonb_sql.c), from
 * their types: value.zone for the one of to_json, row_to_json,
 * array_to_json and to_jsonb, bit k of value.u.basic.integer for operand k
 * of the others. */
static void json_operands(db_stmt_t *s, db_instruction_t *ins, size_t first, size_t arity)
{
    unsigned long mask;
    size_t k;
    if (ins->op == OP_TO_JSONB || ins->op == OP_TO_JSON || ins->op == OP_ROW_TO_JSON) {
        ins->value.zone = (short)(arity && s->stack[first].zone == DB_SMALL_PG + DB_PG_JSON);
        return;
    }
    if (ins->op != OP_JSONB_BUILD_OBJECT && ins->op != OP_JSONB_BUILD_ARRAY && ins->op != OP_JSONB_PAIR &&
        ins->op != OP_JSON_BUILD_OBJECT && ins->op != OP_JSON_BUILD_ARRAY && ins->op != OP_JSON_PAIR)
        return;
    if (ins->value.zone == DB_VARIADIC_LAST) return;
    mask = 0;
    for (k = 0; k < arity && k < sizeof(long) * 8 - 1; k++)
        if (s->stack[first + k].zone == DB_SMALL_PG + DB_PG_JSON) mask |= 1UL << k;
    ins->value.u.basic.integer = (long)mask;
}

/* The operators whose SMALLINT result db_check_program marks for the
 * interpreters to check (DB_SMALL_RESULT). */
static int small_checked(db_op_t op)
{
    return op == OP_NEG || op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV || op == OP_ABS ||
           op == OP_SHIFT_LEFT;
}

db_status_t db_check_program(db_stmt_t *stmt, db_program_t *program, int bound)
{
    size_t i;
    size_t top, arity, j, child;
    int a;
    int b;
    int result, small;
    db_instruction_t *ins;
    db_parameter_t *parameter;
    db_aggregate_t *aggregate;
    db_program_uncompile(stmt->db, program);
    /* Types decide the fast predicate's shape too: examine it again. */
    program->fast_state = 0;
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
                    ins->op != OP_COALESCE && !((ins->op == OP_AND || ins->op == OP_OR) && ins->index);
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
        if (ins->op == OP_TS_MATCH && top >= 2 && (int)stmt->stack[top - 2].u.basic.integer == DB_JSONB)
            ins->op = OP_JSONB_PATH_MATCH;   /* jsonb @@ jsonpath, not a text search */
        if (top >= arity && arity && arity <= 3) {
            db_status_t status;
            status = range_operator(stmt, program, ins, top - arity, arity);
            if (status != DB_OK) return status;
        }
        if ((ins->op == OP_JSONB_CONTAINS || ins->op == OP_JSONB_CONTAINED) && top >= 2 &&
            (db_is_array((int)stmt->stack[top - 2].u.basic.integer) ||
             db_is_array((int)stmt->stack[top - 1].u.basic.integer)))
            /* @> and <@ beside an array: the arrays' (collection.c). */
            ins->op = ins->op == OP_JSONB_CONTAINS ? OP_ARRAY_CONTAINS : OP_ARRAY_CONTAINED;
        if ((ins->op == OP_SUB || ins->op == OP_PIPE) && top >= 2) {
            /* PostgreSQL's jsonb - key and jsonb || jsonb (jsonb_sql.c). */
            int left, right;
            left = (int)stmt->stack[top - 2].u.basic.integer;
            right = (int)stmt->stack[top - 1].u.basic.integer;
            if (ins->op == OP_SUB && left == DB_JSONB) {
                ins->op = OP_JSONB_DELETE;
                ins->index = 2;
            } else if (ins->op == OP_PIPE && (left == DB_JSONB || right == DB_JSONB) &&
                       jsonb_operand(program, &stmt->stack[top - 2]) &&
                       jsonb_operand(program, &stmt->stack[top - 1]))
                ins->op = OP_JSONB_CONCAT;
            else if (ins->op == OP_PIPE) {
                /* PostgreSQL's array || element and element || array; a
                 * quoted string beside an array reads as one of its type. */
                size_t root;
                int side, other;
                ins->value.u.basic.integer = 0;
                side = db_is_array(left) && !db_is_collection(right) ? 1 :
                       db_is_array(right) && !db_is_collection(left) ? 0 : -1;
                other = side == 1 ? right : left;
                root = side >= 0 ? stmt->stack[top - 2 + side].u.basic.text.size : 0;
                if (side >= 0 && other == DB_TEXT && untyped_at(program, root)) {
                    int slot;
                    db_status_t status;
                    status = coerce_at(stmt, program, root, side ? left : right, &slot);
                    if (status != DB_OK) return status;
                    stmt->stack[top - 2 + side].u.basic.integer = slot;
                } else if (side >= 0 && other != DB_NULL && other != DB_UNKNOWN)
                    ins->value.u.basic.integer = side ? DB_PIPE_APPEND : DB_PIPE_PREPEND;
            }
        }
        if (ins->op >= OP_ABS) {
            db_status_t status;
            top -= arity;
            status = coerce_operands(stmt, program, ins, top);
            if (status != DB_OK) return status;
            if (ins->op == OP_CAST && arity == 1 && ins->value.type == DB_TEXT && !ins->value.u.cast.pg_type &&
                ins->value.u.cast.char_limit <= 0 && !ins->value.u.cast.fixed_char && !ins->value.u.cast.bytea &&
                stmt->stack[top].zone == DB_SMALL_PG + DB_PG_INET) {
                /* An inet as text: with its mask, as PostgreSQL's text(inet). */
                db_value_clear(&ins->value);
                ins->op = OP_CONTRIB;
                ins->value.u.basic.integer = CONTRIB_INET_TEXT;
            }
            status = db_scalar_type(stmt, ins, &stmt->stack[top], &result);
            if (status != DB_OK) return status;
            json_operands(stmt, ins, top, arity);
            /* pg_typeof names its argument's declared type, a NULL's too,
             * SMALLINT's and the PostgreSQL types' kept as text as well. */
            if (ins->op == OP_PG_TYPEOF) {
                ins->value.u.basic.integer = stmt->stack[top].u.basic.integer;
                ins->value.zone = (short)(stmt->stack[top].zone == DB_SMALL_YES ? DB_SMALL_RESULT :
                                          db_small_pg(stmt->stack[top].zone) ? stmt->stack[top].zone : 0);
            }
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
            size_t right_root, left_root;
            if (top == 0) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
            right_root = stmt->stack[top - 1].u.basic.text.size;
            b = (int)stmt->stack[--top].u.basic.integer;
            a = b;
            left_root = right_root;
            if (ins->op >= OP_ADD) {
                if (top == 0) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
                left_root = stmt->stack[top - 1].u.basic.text.size;
                a = (int)stmt->stack[--top].u.basic.integer;
            }
            if (ins->op >= OP_ADD && ins->op <= OP_NOT_DISTINCT && a != b) {
                /* A quoted string beside a typed operand takes its type:
                 * any of them in a comparison, a number in arithmetic. */
                int compare;
                db_status_t status;
                compare = ins->op >= OP_EQ;
                if (a == DB_UNKNOWN) parameter_wants(stmt, program, left_root, b);
                else if (b == DB_UNKNOWN) parameter_wants(stmt, program, right_root, a);
                status = DB_OK;
                if (a == DB_TEXT && (compare ? coercible(b) : db_is_numeric(b)) && untyped_at(program, left_root))
                    status = coerce_at(stmt, program, left_root, b, &a);
                else if (b == DB_TEXT && (compare ? coercible(a) : db_is_numeric(a)) && untyped_at(program, right_root))
                    status = coerce_at(stmt, program, right_root, a, &b);
                else if (!compare && b == DB_TEXT && untyped_at(program, right_root) &&
                         untyped_beside(stmt, ins->op, a, 1) != DB_NULL)
                    status = coerce_at(stmt, program, right_root, untyped_beside(stmt, ins->op, a, 1), &b);
                else if (!compare && a == DB_TEXT && untyped_at(program, left_root) &&
                         untyped_beside(stmt, ins->op, b, 0) != DB_NULL)
                    status = coerce_at(stmt, program, left_root, untyped_beside(stmt, ins->op, b, 0), &a);
                if (status != DB_OK) return status;
            }
            if (ins->op >= OP_EQ && ins->op <= OP_NOT_DISTINCT && a == DB_TEXT && b == DB_TEXT) {
                /* A quoted string compared with a uuid or an address. */
                db_status_t status;
                status = pg_literal(stmt, program, left_root, db_small_pg(stmt->stack[top + 1].zone));
                if (status == DB_OK)
                    status = pg_literal(stmt, program, right_root, db_small_pg(stmt->stack[top].zone));
                if (status != DB_OK) return status;
            }
            if (ins->op == OP_IS_NULL || ins->op == OP_IS_NOT_NULL) {
                if (b == DB_RECORD) {
                    /* A record's: NULL when every field is, NOT NULL when
                     * none is (8.8). */
                    db_value_clear(&ins->value);
                    ins->value.u.basic.integer = ins->op == OP_IS_NULL;
                    ins->op = OP_RECORD_NULL;
                    ins->index = 1;
                }
                result = DB_BOOLEAN;
            } else if ((ins->op >= OP_IS_TRUE && ins->op <= OP_IS_NOT_UNKNOWN) ||
                     ins->op == OP_NOT || ins->op == OP_AND || ins->op == OP_OR) {
                if (!accepts(a, DB_BOOLEAN) || !accepts(b, DB_BOOLEAN))
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "logical operators require BOOLEAN");
                result = DB_BOOLEAN;
            } else if (ins->op >= OP_EQ && ins->op <= OP_NOT_DISTINCT) {
                if (a != b && a != DB_NULL && b != DB_NULL &&
                    a != DB_UNKNOWN && b != DB_UNKNOWN && !db_comparable_types(a, b) && !db_zone_mixed(a, b))
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "comparison operands have different types");
                if ((db_is_collection(a) || db_is_collection(b)) && ins->op >= OP_LT && ins->op <= OP_GE)
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "arrays and multisets compare only for equality");
                result = DB_BOOLEAN;
            } else if (db_interval_arithmetic_type(ins->op, a, b) >= 0) {
                result = db_interval_arithmetic_type(ins->op, a, b);
                /* datetime - datetime is PostgreSQL's interval under its
                 * model: a change of the setting prepares it again. */
                if (result == DB_INTERVAL_DT && !db_is_any_interval(a) && !db_is_any_interval(b)) {
                    stmt->resolves = 1;
                    stmt->resolution_serial = stmt->db->resolution_serial;
                    if (stmt->db->settings[DB_SETTING_INTERVAL_MODEL]) result = DB_INTERVAL;
                }
            } else if (db_is_any_interval(a) || db_is_any_interval(b)) {
                return db_fail(stmt->db, DB_TYPE, ins->offset, "unsupported interval arithmetic");
            } else if (db_is_temporal(a) || db_is_temporal(b)) {
                result = db_temporal_arithmetic_type(ins->op,a,b);
                if (result < 0)
                    return db_fail(stmt->db, DB_TYPE, ins->offset, "unsupported temporal arithmetic");
            } else if (ins->op == OP_REM && a == DB_TEXT && b == DB_TEXT) {
                /* pg_trgm's text % text: whether they are similar. */
                result = DB_BOOLEAN;
            } else if ((ins->op == OP_ADD || ins->op == OP_SUB || ins->op == OP_MUL || ins->op == OP_DIV ||
                        ins->op == OP_REM || ins->op == OP_NEG || ins->op == OP_POS) &&
                       (a == DB_UNKNOWN || b == DB_UNKNOWN) &&
                       (accepts(a,DB_INTEGER) && accepts(b,DB_INTEGER))) {
                /* An operand typed later, a correlated query's outer
                 * column, leaves the result's type to it. */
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
        small = result_small(stmt, ins, top, arity, result);
        if (small_checked(ins->op))
            ins->value.zone = (short)(small == DB_SMALL_YES && result == DB_INTEGER ? DB_SMALL_RESULT : 0);
        ins->result_type = result;
        stmt->stack[top].u.basic.text.size = i;
        stmt->stack[top].zone = (short)small;
        stmt->stack[top++].u.basic.integer = result;
    }
    if (top != 1) return db_fail(stmt->db, DB_ERROR, 0, "invalid expression program");
    program->type = (int)stmt->stack[0].u.basic.integer;
    program->small = stmt->stack[0].zone;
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

static int checked_offset(db_op_t op, long a, long b, long *out)
{
    if (op == OP_ADD) {
        if ((b > 0 && a > DB_INTEGER_MAX - b) ||
            (b < 0 && a < DB_INTEGER_MIN - b)) return 0;
        *out = a + b;
    } else if (op == OP_SUB) {
        if ((b < 0 && a > DB_INTEGER_MAX + b) ||
            (b > 0 && a < DB_INTEGER_MIN + b)) return 0;
        *out = a - b;
    } else return 0;
    return 1;
}

/* Access paths can try a bound once per execution. If its type needs
 * conversion or it overflows, the ordinary predicate must evaluate it
 * at its usual time (possibly never, as on an empty table). */
int db_integer_offset(db_op_t op, const db_value_t *a, const db_value_t *b, db_value_t *out)
{
    long value;
    if (a->type != DB_INTEGER || b->type != DB_INTEGER ||
        !checked_offset(op, a->u.basic.integer, b->u.basic.integer, &value)) return 0;
    db_value_clear(out);
    out->type = DB_INTEGER;
    out->u.basic.integer = value;
    return 1;
}

static db_status_t arithmetic(db_t *db, db_op_t op, long a, long b,
                               size_t offset, long *out)
{
    unsigned long x;
    unsigned long y;
    unsigned long limit;
    int negative;
    if (op == OP_ADD || op == OP_SUB) {
        if (!checked_offset(op, a, b, out)) goto overflow;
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
    return db_fail(db, DB_RANGE, offset, "integer out of range");
}

/* A SMALLINT operator's INTEGER result (DB_SMALL_RESULT): PostgreSQL's
 * range error, or the low sixteen bits << keeps, as int2shl does. */
static db_status_t small_result(db_t *db, const db_instruction_t *ins, db_value_t *v)
{
    unsigned long bits;
    if (v->type != DB_INTEGER) return DB_OK;
    if (ins->op == OP_SHIFT_LEFT) {
        bits = (unsigned long)v->u.basic.integer & 0xFFFFUL;
        v->u.basic.integer = bits >= 0x8000UL ? (long)bits - 0x10000L : (long)bits;
        return DB_OK;
    }
    if (v->u.basic.integer < -32768L || v->u.basic.integer > 32767L)
        return db_fail(db, DB_RANGE, ins->offset, "smallint out of range");
    return DB_OK;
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

/* A BIGINT or an INTEGER as a long, when it fits: 0 otherwise. */
/* A whole BIGINT (or an INTEGER) as a long, over all of a long's range. */
int db_value_long(const db_value_t *v, long *out)
{
    unsigned long n, limit;
    int i;
    if (v->type == DB_INTEGER) { *out = v->u.basic.integer; return 1; }
    if (v->type != DB_BIGINT || v->u.num.scale) return 0;
    for (i = DB_PRECISION / 2 - 1; i >= 0 && !v->u.num.pair[i]; i--) {}
    limit = v->u.num.negative ? (unsigned long)LONG_MAX + 1UL : (unsigned long)LONG_MAX;
    for (n = 0; i >= 0; i--) {
        if (n > (limit - v->u.num.pair[i]) / 100) return 0;
        n = n * 100 + v->u.num.pair[i];
    }
    *out = !v->u.num.negative ? (long)n : n ? -(long)(n - 1) - 1 : 0;
    return 1;
}

static int exact_long(const db_value_t *v, long *out)
{
    unsigned long n;
    int i;
    if (v->type == DB_INTEGER) { *out = v->u.basic.integer; return 1; }
    if (v->type != DB_BIGINT || v->u.num.scale) return 0;
    /* Most values are small: their high pairs are zero a word at a time. */
    i = DB_PRECISION / 2 - 1;
    while (i >= (int)sizeof(unsigned long)) {
        unsigned long word;
        memcpy(&word, v->u.num.pair + i + 1 - sizeof(word), sizeof(word));
        if (word) break;
        i -= (int)sizeof(word);
    }
    for (; i >= 0 && !v->u.num.pair[i]; i--) {}
    if (i >= (int)sizeof(long) - 1) return 0;   /* Two digits a pair: up to 2(sizeof(long)-1) digits fit. */
    n = 0;
    for (; i >= 0; i--) n = n * 100 + v->u.num.pair[i];
    *out = v->u.num.negative ? -(long)n : (long)n;
    return 1;
}

int db_value_exact_long(const db_value_t *v, long *out)
{
    return exact_long(v, out);
}

/* Bound operands have a common type. NULL sorts below all non-NULL values.
 * INTEGERs and plain strings, the usual operands, compare here without a
 * stack frame; db_compare_mixed takes the rest. */
/* Two BIGINTs (scale 0, so their pairs line up): the sign, then the
 * pairs from the highest, eight at a time while they agree. */
static int compare_bigints(const db_value_t *a, const db_value_t *b)
{
    unsigned long x, y;
    int i, cmp;
    if (a->u.num.negative != b->u.num.negative) return a->u.num.negative ? -1 : 1;
    i = DB_PRECISION / 2 - 1;
    while (i + 1 >= (int)sizeof(x)) {
        memcpy(&x, a->u.num.pair + i + 1 - sizeof(x), sizeof(x));
        memcpy(&y, b->u.num.pair + i + 1 - sizeof(y), sizeof(y));
        if (x != y) break;
        i -= (int)sizeof(x);
    }
    for (cmp = 0; i >= 0 && !cmp; i--)
        if (a->u.num.pair[i] != b->u.num.pair[i]) cmp = a->u.num.pair[i] < b->u.num.pair[i] ? -1 : 1;
    return a->u.num.negative ? -cmp : cmp;
}

int db_compare_values(const db_value_t *a, const db_value_t *b)
{
    const unsigned char *x, *y;
    size_t length, left, right, i;
    if (a->type == DB_INTEGER && b->type == DB_INTEGER)
        return (a->u.basic.integer > b->u.basic.integer) - (a->u.basic.integer < b->u.basic.integer);
    if (a->type == DB_BIGINT && b->type == DB_BIGINT && !a->u.num.scale && !b->u.num.scale)
        return compare_bigints(a, b);
    /* DOUBLE values are finite: no NaN to order. */
    if (a->type == DB_DOUBLE && b->type == DB_DOUBLE)
        return (a->u.real > b->u.real) - (a->u.real < b->u.real);
    /* VARCHAR under the default collation, and binary strings (BYTEA, the
     * Redis tables' keys): one test, then their bytes. */
    if (a->type != b->type || (a->type != DB_TEXT && a->type != DB_BINARY) ||
        ((long)(a->zone | b->zone) | a->u.basic.integer | b->u.basic.integer))
        return db_compare_mixed(a, b);
    x = (const unsigned char *)a->u.basic.text.data;
    y = (const unsigned char *)b->u.basic.text.data;
    left = a->u.basic.text.size;
    right = b->u.basic.text.size;
    length = left < right ? left : right;
    if (length > 16) {
        int cmp;
        cmp = memcmp(x, y, length);
        if (cmp != 0) return (cmp > 0) - (cmp < 0);
    } else {
        for (i = 0; i < length; i++)
            if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    }
    return (left > right) - (left < right);
}

/* Datetimes by their instant: day, second, microsecond. */
static int temporal_order(const db_value_t *a, const db_value_t *b)
{
    if (a->u.temporal.day != b->u.temporal.day)
        return a->u.temporal.day < b->u.temporal.day ? -1 : 1;
    if (a->u.temporal.second != b->u.temporal.second)
        return a->u.temporal.second < b->u.temporal.second ? -1 : 1;
    return (a->u.temporal.microsecond > b->u.temporal.microsecond) -
           (a->u.temporal.microsecond < b->u.temporal.microsecond);
}

int db_compare_mixed(const db_value_t *a, const db_value_t *b)
{
    size_t length, left, right;
    int cmp;
    if (a->type == DB_INTEGER && b->type == DB_INTEGER)
        return (a->u.basic.integer > b->u.basic.integer) - (a->u.basic.integer < b->u.basic.integer);
    if ((a->type == DB_BIGINT || b->type == DB_BIGINT) && (a->type == DB_BIGINT || a->type == DB_INTEGER) &&
        (b->type == DB_BIGINT || b->type == DB_INTEGER)) {
        long x, y;
        if (exact_long(a, &x) && exact_long(b, &y)) return (x > y) - (x < y);
    }
    if (a->type == DB_TEXT && b->type == DB_TEXT) {
        const unsigned char *x, *y;
        size_t i;
        if (a->zone | b->zone) {
            /* Labels of an enumerated type compare by position; others
             * under a collation other than the default. */
            int collation;
            if (db_enum_tag(a) && db_enum_tag(b)) return (db_enum_tag(a) > db_enum_tag(b)) - (db_enum_tag(a) < db_enum_tag(b));
            collation = db_collate_pick(db_collation_tag(a), db_collation_tag(b));
            if (collation) return db_collate_compare(collation, a, b);
        }
        x = (const unsigned char *)a->u.basic.text.data;
        y = (const unsigned char *)b->u.basic.text.data;
        left = a->u.basic.text.size;
        right = b->u.basic.text.size;
        /* CHAR values compare without their trailing spaces. */
        if (a->u.basic.integer) while (left && x[left - 1] == ' ') left--;
        if (b->u.basic.integer) while (right && y[right - 1] == ' ') right--;
        length = left < right ? left : right;
        if (length > 16) {
            cmp = memcmp(x, y, length);
            if (cmp != 0) return (cmp > 0) - (cmp < 0);
        } else {
            for (i = 0; i < length; i++)
                if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
        }
        return (left > right) - (left < right);
    }
    if (a->type == DB_NULL || b->type == DB_NULL)
        return (a->type != DB_NULL) - (b->type != DB_NULL);
    if (a->type == DB_DOUBLE || b->type == DB_DOUBLE) {
        double x, y;
        x = db_to_double(a);
        y = db_to_double(b);
        return (x > y) - (x < y);
    }
    if (a->type == DB_INTERVAL || b->type == DB_INTERVAL) return db_pgi_compare(a, b);
    if (db_is_wide(a->type) || db_is_wide(b->type) || db_is_interval(a->type)) return db_numeric_compare(a,b);
    if (db_is_collection(a->type)) return db_collection_compare(a, b);
    if (a->type == DB_RECORD && b->type == DB_RECORD) return db_record_compare(a, b);
    if (a->type == DB_JSONB && b->type == DB_JSONB) {
        db_jsonb_t x, y;
        db_jsonb_of(a, &x);
        db_jsonb_of(b, &y);
        return db_jsonb_compare(&x, &y);
    }
    if (db_is_temporal(a->type)) return temporal_order(a, b);
    if (!db_is_string(a->type))
        return (a->u.basic.integer > b->u.basic.integer) - (a->u.basic.integer < b->u.basic.integer);
    left = db_text_key_size(a);
    right = db_text_key_size(b);
    length = left < right ? left : right;
    cmp = length ? memcmp(a->u.basic.text.data, b->u.basic.text.data, length) : 0;
    if (cmp != 0) return (cmp > 0) - (cmp < 0);
    return (left > right) - (left < right);
}

/* A TIMESTAMP or DATE beside a TIMESTAMP WITH TIME ZONE (SQL's
 * comparison of datetimes, PostgreSQL's implicit cast): the first is read
 * in the session's time zone. */
int db_zone_mixed(int a, int b)
{
    /* A local time of day beside one WITH TIME ZONE is read in the
     * session's zone too (LOCALTIME = CURRENT_TIME). */
    return (a == DB_TIMESTAMP_TZ && (b == DB_TIMESTAMP || b == DB_DATE)) ||
           (b == DB_TIMESTAMP_TZ && (a == DB_TIMESTAMP || a == DB_DATE)) ||
           (a == DB_TIME_TZ && b == DB_TIME) || (b == DB_TIME_TZ && a == DB_TIME);
}

/* db_compare_values, a DATE, TIMESTAMP or TIME beside a value WITH TIME
 * ZONE read first in the session's zone, as db_apply compares them. */
db_status_t db_compare_zoned(db_t *db, const db_value_t *a, const db_value_t *b, size_t offset, int *cmp)
{
    db_value_t zoned;
    db_status_t status;
    if (!db_zone_mixed(a->type, b->type)) {
        *cmp = db_compare_values(a, b);
        return DB_OK;
    }
    if (db_has_zone(a->type)) {
        status = db_zone_from_local(db, b, db_session_minutes_for(db, b), offset, &zoned);
        if (status == DB_OK) *cmp = db_compare_values(a, &zoned);
    } else {
        status = db_zone_from_local(db, a, db_session_minutes_for(db, a), offset, &zoned);
        if (status == DB_OK) *cmp = db_compare_values(&zoned, b);
    }
    return status;
}

#define DB_EXACT(type) ((type) == DB_INTEGER || (type) == DB_BIGINT || (type) == DB_DECIMAL)

db_status_t db_apply(db_t *db, db_op_t op, const db_value_t *a,
                      const db_value_t *b, size_t offset, db_value_t *out)
{
    int comparison;
    /* Arithmetic of exact numbers, one of them wide, as the tests below
     * would reach it. */
    if (op >= OP_ADD && op <= OP_REM && DB_EXACT(a->type) && DB_EXACT(b->type) &&
        (a->type != DB_INTEGER || b->type != DB_INTEGER)) {
        db_value_clear(out);
        return db_numeric_op(db, op, a, b, offset, out);
    }
    if (db_zone_mixed(a->type, b->type) && ((op >= OP_EQ && op <= OP_GE) || op == OP_SUB || op == OP_DISTINCT ||
                                             op == OP_NOT_DISTINCT)) {
        db_value_t zoned;
        const db_value_t *local;
        db_status_t status;
        local = db_has_zone(a->type) ? b : a;
        status = db_zone_from_local(db, local, db_session_minutes_for(db, local), offset, &zoned);
        if (status != DB_OK) return status;
        return local == a ? db_apply(db, op, &zoned, b, offset, out) : db_apply(db, op, a, &zoned, offset, out);
    }
    db_value_clear(out);
    if (op == OP_REM && a->type == DB_TEXT && b->type == DB_TEXT) return db_trigram_match(db, a, b, out);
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
    /* So do two strings, or two DOUBLE values, compared. */
    if (((a->type == DB_TEXT && b->type == DB_TEXT) || (a->type == DB_DOUBLE && b->type == DB_DOUBLE)) &&
        op >= OP_EQ && op <= OP_GE) {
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
        return DB_OK;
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
        (db_is_any_interval(a->type) || db_is_any_interval(b->type) ||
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
        /* A product or quotient too small for a DOUBLE fails, as in
         * PostgreSQL, rather than becoming zero. */
        if (r == 0.0 && x != 0.0 && ((op == OP_MUL && y != 0.0) || op == OP_DIV))
            return db_fail(db, DB_RANGE, offset, "value out of range: underflow");
        return db_double_value(db, r, offset, out);
    }
    if ((op == OP_POS || op == OP_NEG || (op >= OP_ADD && op <= OP_REM)) &&
        (db_is_wide(a->type) || db_is_wide(b->type)))
        return db_numeric_op(db,op,a,b,offset,out);
    if (op == OP_NOT) {
        out->type = DB_BOOLEAN; out->u.basic.integer = !a->u.basic.integer;
    } else if (op == OP_NEG || op == OP_POS) {
        if (op == OP_NEG && a->u.basic.integer == DB_INTEGER_MIN)
            return db_fail(db, DB_RANGE, offset, "integer out of range");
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
    if (ins->op == OP_COLUMN || ins->op == OP_SET_FIELD || ins->op == OP_GROUP || ins->op == OP_SLOT ||
        ins->op == OP_OUTPUT) return row[ins->index];
    if (ins->op == OP_WINDOW) {
        /* A window's count or sum folded as an INTEGER is its BIGINT. */
        db_value_t v;
        v = row[ins->index];
        if (v.type == DB_INTEGER && ins->result_type == DB_BIGINT) db_widen(&v, DB_BIGINT);
        return v;
    }
    if (ins->op == OP_ROW_ID) {
        unsigned long id;
        /* MERGE's source mark: none in a row the FULL JOIN with its
         * target (the ROW_ID's join) adds for a target row nothing
         * matched, when that join drains (select.c, unmatched_right). */
        if (ins->value.u.basic.integer == DB_ROW_ID_SOURCE)
            return db_row_id_value(ins->index && stmt->join_floor == ins->index ? 0 : 1);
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
                if (now.type == DB_TIMESTAMP || now.type == DB_TIMESTAMP_TZ) t.day++;
            }
        }
        if (t.day <= DB_LAST_DAY) now.u.temporal = t;
        else now.u.temporal.microsecond -= now.u.temporal.microsecond % step;
        return now;
    }
    if (ins->op == OP_ROW_START) return db_temporal_part(DB_TIMESTAMP, stmt->db->version_time);
    if (ins->op == OP_AGG) {
        /* A count or sum folded as an INTEGER is the BIGINT it declares. */
        db_value_t v;
        v = stmt->aggregate_values[ins->index];
        if (v.type == DB_INTEGER && ins->result_type == DB_BIGINT) db_widen(&v, DB_BIGINT);
        return v;
    }
    if (ins->op == OP_PARAM)
        return ((db_parameter_t *)DB_VDATA(&stmt->parameters))[ins->index].value;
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

/* INTEGER arithmetic a fast comparison may compute: two leaves, they and
 * the operator declared INTEGER. A retyped program (db_check_program) is
 * examined again. */
static int fast_arithmetic_op(const db_instruction_t *ins)
{
    return ins->result_type == DB_INTEGER && ins[-1].result_type == DB_INTEGER &&
           ins[-2].result_type == DB_INTEGER &&
           (ins->op == OP_ADD || ins->op == OP_SUB || ins->op == OP_MUL || ins->op == OP_DIV || ins->op == OP_REM ||
            (ins->op == OP_MOD && ins->index == 2));
}

/* The shapes of LIKE patterns matched directly: exact text; a prefix and
 * a suffix around one run of percents (x, y: where the run starts and
 * ends); %infix% (x, y: the infix). Patterns with '_', other percents or
 * a backslash (an escape in PostgreSQL's sessions) go to the
 * interpreter. */
enum { LIKE_OTHER, LIKE_EXACT, LIKE_AROUND, LIKE_INFIX };

static unsigned char like_parse(const char *p, size_t m, size_t *x, size_t *y)
{
    size_t i, first, last, lo, hi;
    first = last = DB_NONE;
    for (i = 0; i < m; i++) {
        if (p[i] == '_' || p[i] == '\\') return LIKE_OTHER;
        if (p[i] == '%') {
            if (first == DB_NONE) first = i;
            last = i;
        }
    }
    if (first == DB_NONE) return LIKE_EXACT;
    for (i = first; i <= last; i++) if (p[i] != '%') break;
    if (i > last) {
        *x = first;
        *y = last;
        return LIKE_AROUND;
    }
    if (first != 0 || last != m - 1) return LIKE_OTHER;
    for (lo = first; lo < m && p[lo] == '%'; lo++) {}
    for (hi = last + 1; hi > lo && p[hi - 1] == '%'; hi--) {}
    for (i = lo; i < hi; i++) if (p[i] == '%') return LIKE_OTHER;
    *x = lo;
    *y = hi;
    return LIKE_INFIX;
}

static int like_match(unsigned char shape, size_t x, size_t y, const char *v, size_t n, const char *p, size_t m)
{
    size_t i, j, k;
    if (shape == LIKE_EXACT) return n == m && (!n || !memcmp(v, p, n));
    if (shape == LIKE_AROUND) {
        k = m - y - 1;
        return n >= x + k && (!x || !memcmp(v, p, x)) && (!k || !memcmp(v + n - k, p + y + 1, k));
    }
    /* %infix%: the first byte finds candidates; the rest compares inline. */
    k = y - x;
    if (k > n) return 0;
    if (!k) return 1;
    for (i = 0; i + k <= n; i++) {
        if (v[i] != p[x]) continue;
        for (j = 1; j < k && v[i + j] == p[x + j]; j++) {}
        if (j == k) return 1;
    }
    return 0;
}

enum { FAST_LEAF, FAST_ARITH, FAST_TEXT };

/* The operand of a comparison ending just before end: a leaf; INTEGER
 * arithmetic of two leaves; or SUBSTRING (in characters), UPPER or LOWER
 * of leaves, giving TEXT. Its first code position, or DB_NONE. */
static size_t fast_operand_start(const db_instruction_t *code, size_t end, unsigned char *kind)
{
    const db_instruction_t *ins;
    size_t arity, i;
    if (!end) return DB_NONE;
    ins = code + end - 1;
    if (fast_leaf_op((int)ins->op)) {
        *kind = FAST_LEAF;
        return end - 1;
    }
    if (ins->op == OP_SUBSTRING && (ins->index == 2 || ins->index == 3) && ins->value.u.basic.integer != 1 &&
        ins->result_type == DB_TEXT) {
        arity = ins->index;
        *kind = FAST_TEXT;
    } else if ((ins->op == OP_UPPER || ins->op == OP_LOWER) && ins->index == 1 && ins->result_type == DB_TEXT) {
        arity = 1;
        *kind = FAST_TEXT;
    } else if (ins->op == OP_ADD || ins->op == OP_SUB || ins->op == OP_MUL || ins->op == OP_DIV ||
               ins->op == OP_REM || (ins->op == OP_MOD && ins->index == 2)) {
        arity = 2;
        *kind = FAST_ARITH;
    } else return DB_NONE;
    if (end - 1 < arity) return DB_NONE;
    for (i = 1; i <= arity; i++)
        if (!fast_leaf_op((int)code[end - 1 - i].op)) return DB_NONE;
    if (*kind == FAST_ARITH && !fast_arithmetic_op(ins)) return DB_NONE;
    return end - 1 - arity;
}

/* The order an IN list's literals are searched in: INTEGERs by value,
 * plain TEXTs by their bytes (equal when the interpreter's are), NULLs
 * last. */
static int in_order(const db_value_t *a, const db_value_t *b)
{
    size_t n;
    int c;
    if (a->type == DB_NULL || b->type == DB_NULL) return (a->type == DB_NULL) - (b->type == DB_NULL);
    if (a->type == DB_INTEGER)
        return (a->u.basic.integer > b->u.basic.integer) - (a->u.basic.integer < b->u.basic.integer);
    n = a->u.basic.text.size < b->u.basic.text.size ? a->u.basic.text.size : b->u.basic.text.size;
    c = n ? memcmp(a->u.basic.text.data, b->u.basic.text.data, n) : 0;
    if (c) return c < 0 ? -1 : 1;
    return (a->u.basic.text.size > b->u.basic.text.size) - (a->u.basic.text.size < b->u.basic.text.size);
}

static int compare_in_items(const void *a, const void *b)
{
    return in_order(&((const db_instruction_t *)a)->value, &((const db_instruction_t *)b)->value);
}

/* x IN (literals): all INTEGERs, or all TEXTs without padding or a
 * collation, each its own type (none widened), NULLs among them. They
 * are sorted in place, as no comparison of them can fail and the
 * outcome is the same in any order, for fast_in to search: operand[1]
 * the first, operand[2] those not NULL, kind[0] whether one is. */
static size_t fast_in_list(db_program_t *p, db_instruction_t *code, size_t end, size_t *node)
{
    db_instruction_t *ins;
    db_fast_term_t *term;
    size_t start, first, count, k, known;
    int type, nulls;
    ins = code + end - 1;
    if (ins->index < 2 || end - 1 < ins->index || p->fast_count == DB_FAST_TERMS) return DB_NONE;
    start = end - 1 - ins->index;
    if (!fast_leaf_op((int)code[start].op)) return DB_NONE;
    first = start + 1;
    count = ins->index - 1;
    type = DB_NULL;
    nulls = 0;
    for (k = 0; k < count; k++) {
        const db_instruction_t *item;
        item = code + first + k;
        if (item->op != OP_LITERAL) return DB_NONE;
        if (item->value.type == DB_NULL) {
            nulls = 1;
            continue;
        }
        if ((item->value.type != DB_INTEGER && item->value.type != DB_TEXT) ||
            item->result_type != (int)item->value.type || (type != DB_NULL && (int)item->value.type != type) ||
            (item->value.type == DB_TEXT && (item->value.u.basic.integer || item->value.zone)))
            return DB_NONE;
        type = (int)item->value.type;
    }
    if (type == DB_NULL) return DB_NONE;
    qsort(code + first, count, sizeof(*code), compare_in_items);
    for (known = 0; known < count && code[first + known].value.type != DB_NULL; known++) {}
    *node = p->fast_count;
    term = &p->fast[p->fast_count++];
    term->op = OP_IN;
    term->operand[0] = start;
    term->operand[1] = first;
    term->operand[2] = known;
    term->kind[0] = (unsigned char)nulls;
    term->wild = code[start].op == OP_OUTER || code[start].op == OP_VARIABLE;
    term->computed = 0;
    term->like_shape = LIKE_OTHER;
    return start;
}

/* Recognize the predicate ending just before end: AND, OR and NOT over
 * comparisons of leaves. Return the code position where it starts, or
 * DB_NONE when the shape is not fast; *node is its term. */
static size_t fast_parse(db_program_t *p, size_t end, size_t *node)
{
    const db_instruction_t *code, *ins;
    db_fast_term_t *term;
    size_t start, arity, i, left, right;
    if (!end) return DB_NONE;
    code = (const db_instruction_t *)ds_vec_data(&p->code);
    ins = code + end - 1;
    if (ins->op == OP_AND || ins->op == OP_OR || ins->op == OP_NOT) {
        start = fast_parse(p, end - 1, &right);
        left = right;
        if (start != DB_NONE && ins->op != OP_NOT) start = fast_parse(p, start, &left);
        if (start == DB_NONE || p->fast_count == DB_FAST_TERMS) return DB_NONE;
        *node = p->fast_count;
        term = &p->fast[p->fast_count++];
        term->op = (int)ins->op;
        term->operand[0] = left;
        term->operand[1] = right;
        term->wild = 0;
        term->computed = 0;
        return start;
    }
    if (ins->op == OP_SUBQUERY && ins->index == 1 && ins->value.u.query->kind == SOURCE_EXISTS) {
        /* EXISTS correlated by one value through a column equality: its
         * automatic index answers once built and exact (db_auto_exists).
         * The query cannot raise an error, so skipping it is unobservable. */
        if (ins->value.u.query->correlated != 1 || end < 2 || p->fast_count == DB_FAST_TERMS ||
            !fast_leaf_op((int)code[end - 2].op) || !db_exists_indexable(ins->value.u.query)) return DB_NONE;
        *node = p->fast_count;
        term = &p->fast[p->fast_count++];
        term->op = OP_SUBQUERY;
        term->operand[0] = end - 2;
        term->operand[1] = end - 1;
        term->wild = 1;
        term->computed = 0;
        return end - 2;
    }
    if (ins->op == OP_SUBQUERY && ins->index == 1) {
        /* x = ANY (query) and the like, uncorrelated: the materialized
         * rows decide without the interpreter. */
        const db_derived_t *d;
        d = ins->value.u.query;
        if ((d->kind != SOURCE_ANY && d->kind != SOURCE_ALL) || d->row_width || d->correlated || d->match_type ||
            end < 2 || p->fast_count == DB_FAST_TERMS || !fast_leaf_op((int)code[end - 2].op)) return DB_NONE;
        *node = p->fast_count;
        term = &p->fast[p->fast_count++];
        term->op = OP_SUBQUERY;
        term->operand[0] = end - 2;
        term->operand[1] = end - 1;
        term->wild = 1;
        term->computed = 0;
        return end - 2;
    }
    if (ins->op >= OP_EQ && ins->op <= OP_GE) {
        /* Operands computed from leaves: INTEGER arithmetic (x % 2 = 0,
         * a + b = c), or SUBSTRING, UPPER or LOWER compared for equality
         * with a leaf. */
        size_t operand[2], pos;
        unsigned char kind[2];
        int k;
        pos = end - 1;
        for (k = 1; k >= 0; k--) {
            size_t from;
            from = fast_operand_start(code, pos, &kind[k]);
            if (from == DB_NONE) return DB_NONE;
            operand[k] = pos - 1;
            pos = from;
        }
        if (kind[0] != FAST_LEAF || kind[1] != FAST_LEAF) {
            if ((kind[0] == FAST_TEXT || kind[1] == FAST_TEXT) &&
                ((ins->op != OP_EQ && ins->op != OP_NE) || (kind[0] != FAST_LEAF && kind[1] != FAST_LEAF)))
                return DB_NONE;
            if (p->fast_count == DB_FAST_TERMS) return DB_NONE;
            *node = p->fast_count;
            term = &p->fast[p->fast_count++];
            term->op = (int)ins->op;
            term->wild = 0;
            term->computed = 1;
            /* Computations can fail: a row is dropped before the predicate
             * runs only by one that cannot (db_may_pass). */
            p->fast_eager = 1;
            for (i = pos; i < end - 1; i++)
                if (code[i].op == OP_OUTER || code[i].op == OP_VARIABLE) term->wild = 1;
            for (k = 0; k < 2; k++) {
                term->operand[k] = operand[k];
                term->kind[k] = kind[k];
            }
            return pos;
        }
    }
    if (ins->op == OP_IN) return fast_in_list(p, (db_instruction_t *)ds_vec_data(&p->code), end, node);
    if (ins->op >= OP_EQ && ins->op <= OP_GE) arity = 2;
    else if (ins->op == OP_LIKE && ins->index == 2) arity = 2;
    else if (ins->op == OP_BETWEEN || ins->op == OP_BETWEEN_SYMMETRIC) arity = 3;
    else if (ins->op == OP_IS_NULL || ins->op == OP_IS_NOT_NULL) arity = 1;
    else return DB_NONE;
    if (end - 1 < arity || p->fast_count == DB_FAST_TERMS) return DB_NONE;
    start = end - 1 - arity;
    *node = p->fast_count;
    term = &p->fast[p->fast_count++];
    term->op = (int)ins->op;
    term->wild = 0;
    term->computed = 0;
    term->like_shape = LIKE_OTHER;
    for (i = 0; i < arity; i++) {
        if (!fast_leaf_op((int)code[start + i].op)) return DB_NONE;
        term->operand[i] = start + i;
        if (code[start + i].op == OP_OUTER || code[start + i].op == OP_VARIABLE) term->wild = 1;
    }
    if (ins->op == OP_LIKE && code[start + 1].op == OP_LITERAL && code[start + 1].value.type == DB_TEXT &&
        !code[start + 1].value.u.basic.integer)
        term->like_shape = like_parse(code[start + 1].value.u.basic.text.data, code[start + 1].value.u.basic.text.size,
                                      &term->like_x, &term->like_y);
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

/* A comparison: 1 TRUE, 0 FALSE, 2 UNKNOWN, -1 when the operands are not
 * numbers, strings, datetimes or booleans of one kind and the interpreter
 * must decide. */
#define FAST_VALUE(s, params, ins, row) \
    ((ins)->op == OP_COLUMN ? (row) + (ins)->index : (ins)->op == OP_LITERAL ? &(ins)->value : \
     (ins)->op == OP_PARAM ? &(params)[(ins)->index].value : fast_value(s, params, ins, row))

int db_fast_term_rest(db_stmt_t *s, const db_parameter_t *params, const db_instruction_t *code,
                      const db_fast_term_t *t, const db_value_t *row, const db_value_t *a);

/* C89 leaves the rounding of negative quotients to the compiler; native
 * division serves only when it truncates toward zero, as SQL requires. */
#define TRUNCATING_DIVISION (-7 / 2 == -3 && -7 % 2 == -1)

/* leaf op leaf for an arithmetic comparison, its operands' and its own
 * declared types INTEGER (fast_parse checked): 1 with the value in *out,
 * 2 for NULL, -1 when the interpreter must decide (another type, or an
 * error to raise). */
static int fast_compute(db_stmt_t *s, const db_parameter_t *params, const db_instruction_t *ins,
                        const db_value_t *row, long *out)
{
    const db_value_t *x, *y;
    long a, b, r;
    x = FAST_VALUE(s, params, ins - 2, row);
    y = FAST_VALUE(s, params, ins - 1, row);
    if (x->type != DB_INTEGER || y->type != DB_INTEGER) {
        /* NULL arithmetic is NULL, unless the other side is not an INTEGER. */
        if ((x->type != DB_NULL && x->type != DB_INTEGER) || (y->type != DB_NULL && y->type != DB_INTEGER))
            return -1;
        return 2;
    }
    a = x->u.basic.integer;
    b = y->u.basic.integer;
    switch (ins->op) {
#if LONG_MAX > 2147483647L
    case OP_ADD: r = a + b; break;
    case OP_SUB: r = a - b; break;
    case OP_MUL: r = a * b; break;
#endif
    case OP_DIV:
        if (!TRUNCATING_DIVISION || b == 0 || (a == DB_INTEGER_MIN && b == -1)) return -1;
        r = a / b;
        break;
    case OP_REM: case OP_MOD:
        if (!TRUNCATING_DIVISION || b == 0 || b == -1) return -1;
        r = a % b;
        break;
    default: return -1;
    }
    /* Past SMALLINT's range: an INTEGER's, or the interpreter's error. */
    if ((r < -32768L || r > 32767L) && (r < DB_INTEGER_MIN || r > DB_INTEGER_MAX || ins->value.zone == DB_SMALL_RESULT))
        return -1;
    *out = r;
    return 1;
}

/* A comparison whose operands are leaves or leaf op leaf. Both operands
 * are evaluated, as the interpreter evaluates them, before NULL decides. */
static int fast_arithmetic(db_stmt_t *s, const db_parameter_t *params, const db_instruction_t *code,
                           const db_fast_term_t *t, const db_value_t *row)
{
    const db_value_t *x;
    long v[2];
    int k, r, null;
    null = 0;
    for (k = 0; k < 2; k++) {
        if (t->kind[k] == FAST_ARITH) {
            r = fast_compute(s, params, code + t->operand[k], row, &v[k]);
            if (r < 0) return -1;
            null |= r == 2;
        } else {
            x = FAST_VALUE(s, params, code + t->operand[k], row);
            if (x->type == DB_INTEGER) v[k] = x->u.basic.integer;
            else if (x->type == DB_NULL) null = 1;
            else return -1;
        }
    }
    if (null) return 2;
    switch (t->op) {
    case OP_EQ: return v[0] == v[1];
    case OP_NE: return v[0] != v[1];
    case OP_LT: return v[0] < v[1];
    case OP_LE: return v[0] <= v[1];
    case OP_GT: return v[0] > v[1];
    default: return v[0] >= v[1];
    }
}

/* SUBSTRING, UPPER or LOWER of ASCII TEXT, = or <> a TEXT leaf, as the
 * functions and the comparison compute it: NULL for a NULL argument, the
 * function's errors (a negative length) and any other input to the
 * interpreter. */
static int fast_text(db_stmt_t *s, const db_parameter_t *params, const db_instruction_t *code,
                     const db_fast_term_t *t, const db_value_t *row)
{
    const db_instruction_t *fn;
    const db_value_t *x, *other, *arg;
    const unsigned char *p, *q;
    size_t n, i, start, end;
    int side, eq;
    side = t->kind[0] == FAST_TEXT ? 0 : 1;
    fn = code + t->operand[side];
    other = FAST_VALUE(s, params, code + t->operand[1 - side], row);
    for (i = fn->index; i > 0; i--)
        if (FAST_VALUE(s, params, fn - i, row)->type == DB_NULL) return 2;
    x = FAST_VALUE(s, params, fn - fn->index, row);
    if (x->type != DB_TEXT || x->u.basic.integer) return -1;
    p = (const unsigned char *)x->u.basic.text.data;
    n = x->u.basic.text.size;
    for (i = 0; i < n; i++)
        if (p[i] & 0x80) return -1;
    start = 0;
    end = n;
    if (fn->op == OP_SUBSTRING) {
        long first;
        unsigned long count, missing;
        arg = FAST_VALUE(s, params, fn - fn->index + 1, row);
        if (arg->type != DB_INTEGER) return -1;
        first = arg->u.basic.integer;
        if (first > 1) start = (unsigned long)(first - 1) < n ? (size_t)(first - 1) : n;
        if (fn->index == 3) {
            arg = FAST_VALUE(s, params, fn - 1, row);
            if (arg->type != DB_INTEGER || arg->u.basic.integer < 0) return -1;
            count = (unsigned long)arg->u.basic.integer;
            if (first < 1) {
                missing = 1UL - (unsigned long)first;
                count = count > missing ? count - missing : 0;
            }
            if (count < end - start) end = start + (size_t)count;
        }
    }
    if (other->type == DB_NULL) return 2;
    /* A collation decides tagged strings (F690): the interpreter's. */
    if (other->type != DB_TEXT || other->u.basic.integer || (x->zone | other->zone)) return -1;
    q = (const unsigned char *)other->u.basic.text.data;
    eq = other->u.basic.text.size == end - start;
    if (eq && fn->op == OP_SUBSTRING) eq = !memcmp(p + start, q, end - start);
    else if (eq) {
        for (i = 0; i < n; i++) {
            unsigned int c;
            c = p[i];
            if (fn->op == OP_UPPER && c >= 'a' && c <= 'z') c -= 'a' - 'A';
            else if (fn->op == OP_LOWER && c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if (c != q[i]) { eq = 0; break; }
        }
    }
    return t->op == OP_EQ ? eq : !eq;
}

/* x IN the literals fast_in_list sorted: a search for x's value, of
 * their type; -1 for another. */
static int fast_in(const db_instruction_t *code, const db_fast_term_t *t, const db_value_t *a)
{
    size_t lo, hi, mid;
    int c;
    if (a->type == DB_NULL) return 2;
    if (a->type != code[t->operand[1]].value.type || (a->type == DB_TEXT && (a->u.basic.integer || a->zone)))
        return -1;
    lo = 0;
    hi = t->operand[2];
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        c = in_order(a, &code[t->operand[1] + mid].value);
        if (!c) return 1;
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return t->kind[0] ? 2 : 0;
}

/* Two INTEGERs here; any other term in db_fast_term_rest. */
static int fast_term(db_stmt_t *s, const db_parameter_t *params, const db_instruction_t *code,
                     const db_fast_term_t *t, const db_value_t *row)
{
    const db_value_t *a, *b;
    const db_instruction_t *ia, *ib;
    long x, y;
    if (t->computed)
        return t->kind[0] == FAST_TEXT || t->kind[1] == FAST_TEXT ? fast_text(s, params, code, t, row) :
               fast_arithmetic(s, params, code, t, row);
    ia = code + t->operand[0];
    a = FAST_VALUE(s, params, ia, row);
    if (t->op == OP_IN) return fast_in(code, t, a);
    if (t->op >= OP_EQ && t->op <= OP_GE && a->type == DB_INTEGER) {
        ib = code + t->operand[1];
        b = FAST_VALUE(s, params, ib, row);
        if (b->type == DB_INTEGER) {
            x = a->u.basic.integer;
            y = b->u.basic.integer;
            switch (t->op) {
            case OP_EQ: return x == y;
            case OP_NE: return x != y;
            case OP_LT: return x < y;
            case OP_LE: return x <= y;
            case OP_GT: return x > y;
            default: return x >= y;
            }
        }
    } else if (t->op == OP_BETWEEN && a->type == DB_INTEGER) {
        const db_value_t *c;
        ib = code + t->operand[1];
        b = FAST_VALUE(s, params, ib, row);
        ib = code + t->operand[2];
        c = FAST_VALUE(s, params, ib, row);
        if (b->type == DB_INTEGER && c->type == DB_INTEGER)
            return a->u.basic.integer >= b->u.basic.integer && a->u.basic.integer <= c->u.basic.integer;
    } else if ((t->op == OP_EQ || t->op == OP_NE) && a->type == DB_TEXT && !a->u.basic.integer) {
        /* Unpadded strings are equal when their bytes are. */
        ib = code + t->operand[1];
        b = FAST_VALUE(s, params, ib, row);
        if (b->type == DB_TEXT && !b->u.basic.integer && !(a->zone | b->zone)) {
            const unsigned char *p, *q;
            size_t n, i;
            n = a->u.basic.text.size;
            x = n == b->u.basic.text.size;
            if (x && n) {
                p = (const unsigned char *)a->u.basic.text.data;
                q = (const unsigned char *)b->u.basic.text.data;
                if (n > 16) x = !memcmp(p, q, n);
                else for (i = 0; i < n; i++) if (p[i] != q[i]) { x = 0; break; }
            }
            return t->op == OP_EQ ? (int)x : !x;
        }
    } else if ((a->type == DB_DATE || a->type == DB_TIMESTAMP || a->type == DB_DECIMAL) &&
               ((t->op >= OP_EQ && t->op <= OP_GE) || t->op == OP_BETWEEN)) {
        /* A date or timestamp beside either, an exact number beside an
         * exact number or an INTEGER: as db_compare_values compares them. */
#define SAME_ORDER(a, b) ((a)->type == DB_DECIMAL ? (b)->type == DB_DECIMAL || (b)->type == DB_INTEGER : \
                          (b)->type == DB_DATE || (b)->type == DB_TIMESTAMP)
        int cmp;
        ib = code + t->operand[1];
        b = FAST_VALUE(s, params, ib, row);
        if (SAME_ORDER(a, b)) {
            cmp = a->type == DB_DECIMAL ? db_numeric_compare(a, b) : temporal_order(a, b);
            switch (t->op) {
            case OP_EQ: return cmp == 0;
            case OP_NE: return cmp != 0;
            case OP_LT: return cmp < 0;
            case OP_LE: return cmp <= 0;
            case OP_GT: return cmp > 0;
            case OP_GE: return cmp >= 0;
            default: {
                const db_value_t *c;
                /* Below the lower bound: FALSE, whatever the upper. */
                if (cmp < 0) return 0;
                ib = code + t->operand[2];
                c = FAST_VALUE(s, params, ib, row);
                if (c->type == DB_NULL) return 2;
                if (SAME_ORDER(a, c))
                    return (a->type == DB_DECIMAL ? db_numeric_compare(a, c) : temporal_order(a, c)) <= 0;
            }
            }
        }
#undef SAME_ORDER
    }
    return db_fast_term_rest(s, params, code, t, row, a);
}

/* LIKE without ESCAPE, as like() matches bytes: an exact, prefix,
 * suffix or infix pattern directly; -1 for any other. */
static int fast_like(const db_value_t *a, const db_value_t *b)
{
    unsigned char shape;
    size_t x, y;
    if (a->type == DB_NULL || b->type == DB_NULL) return 2;
    if (a->type != DB_TEXT || b->type != DB_TEXT || (a->zone | b->zone)) return -1;
    x = y = 0;
    shape = like_parse(b->u.basic.text.data, b->u.basic.text.size, &x, &y);
    if (shape == LIKE_OTHER) return -1;
    return like_match(shape, x, y, a->u.basic.text.data, a->u.basic.text.size,
                      b->u.basic.text.data, b->u.basic.text.size);
}

/* The kinds of values fast_order compares by db_compare_values, as the
 * interpreter compares them: numbers (1), datetimes (2) and booleans (3),
 * 0 for the others. */
static int order_kind(int type)
{
    if (type == DB_INTEGER || type == DB_BIGINT || type == DB_DECIMAL || type == DB_DOUBLE) return 1;
    if (db_is_temporal(type)) return 2;
    return type == DB_BOOLEAN ? 3 : 0;
}

/* a op b, or a BETWEEN b AND c, of values none NULL (c is b for the
 * others, and for BETWEEN with one column for both bounds): 1 TRUE, 0
 * FALSE, -1 for the interpreter to decide. */
static int fast_order(int op, const db_value_t *a, const db_value_t *b, const db_value_t *c)
{
    long x, lo, hi;
#define AS_LONG(v, out) ((v)->type == DB_INTEGER ? (*(out) = (v)->u.basic.integer, 1) : exact_long(v, out))
    if ((a->type == DB_BIGINT || b->type == DB_BIGINT || c->type == DB_BIGINT) &&
        AS_LONG(a, &x) && AS_LONG(b, &lo) && (c == b ? (hi = lo, 1) : AS_LONG(c, &hi))) {
#undef AS_LONG
        /* BIGINTs that fit a long (ROW_NUMBER, COUNT) compare as
         * db_compare_values compares them. */
        switch (op) {
        case OP_EQ: return x == lo;
        case OP_NE: return x != lo;
        case OP_LT: return x < lo;
        case OP_LE: return x <= lo;
        case OP_GT: return x > lo;
        case OP_GE: return x >= lo;
        case OP_BETWEEN_SYMMETRIC:
            if (lo > hi) { long swap; swap = lo; lo = hi; hi = swap; }
            return x >= lo && x <= hi;
        case OP_BETWEEN: return x >= lo && x <= hi;
        default: return -1;
        }
    }
    if (a->type != DB_INTEGER || b->type != DB_INTEGER || c->type != DB_INTEGER) {
        int kind;
        /* Strings, numbers, datetimes and booleans compare as the
         * interpreter compares them; a datetime beside one WITH TIME ZONE
         * is read in the session's zone first, by the interpreter. */
        kind = a->type == DB_TEXT && b->type == DB_TEXT && c->type == DB_TEXT ? 4 : order_kind(a->type);
        if (kind == 4) {
            if ((op == OP_EQ || op == OP_NE) && !a->u.basic.integer && !b->u.basic.integer &&
                !(a->zone | b->zone)) {
                /* Unpadded strings are equal when their bytes are. */
                x = a->u.basic.text.size == b->u.basic.text.size &&
                    (!a->u.basic.text.size ||
                     !memcmp(a->u.basic.text.data, b->u.basic.text.data, a->u.basic.text.size));
                return op == OP_EQ ? (int)x : !x;
            }
        } else if (!kind || order_kind(b->type) != kind || order_kind(c->type) != kind ||
                   (kind == 2 && (a->type != b->type || a->type != c->type) &&
                    (db_zone_mixed(a->type, b->type) || db_zone_mixed(a->type, c->type) ||
                     db_zone_mixed(b->type, c->type))))
            return -1;
        if (kind == 2) {
            x = temporal_order(a, b);
            hi = c == b ? x : temporal_order(a, c);
            lo = op == OP_BETWEEN_SYMMETRIC ? temporal_order(b, c) : 0;
        } else {
            x = db_compare_values(a, b);
            hi = c == b ? x : db_compare_values(a, c);
            lo = op == OP_BETWEEN_SYMMETRIC ? db_compare_values(b, c) : 0;
        }
        if (lo > 0) {
            long swap;
            swap = x; x = hi; hi = swap;
        }
        switch (op) {
        case OP_EQ: return x == 0;
        case OP_NE: return x != 0;
        case OP_LT: return x < 0;
        case OP_LE: return x <= 0;
        case OP_GT: return x > 0;
        case OP_GE: return x >= 0;
        default: return x >= 0 && hi <= 0;
        }
    }
    x = a->u.basic.integer;
    lo = b->u.basic.integer;
    hi = c->u.basic.integer;
    switch (op) {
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

int db_fast_term_rest(db_stmt_t *s, const db_parameter_t *params, const db_instruction_t *code,
                      const db_fast_term_t *t, const db_value_t *row, const db_value_t *a)
{
    const db_value_t *b, *c;
    if (t->op == OP_IS_NULL) return a->type == DB_NULL;
    if (t->op == OP_LIKE) {
        if (t->like_shape) {
            /* A literal pattern, parsed when the predicate was examined. */
            const db_value_t *b;
            if (a->type == DB_NULL) return 2;
            if (a->type != DB_TEXT || a->zone) return -1;
            b = &code[t->operand[1]].value;
            return like_match(t->like_shape, t->like_x, t->like_y, a->u.basic.text.data, a->u.basic.text.size,
                              b->u.basic.text.data, b->u.basic.text.size);
        }
        return fast_like(a, fast_value(s, params, code + t->operand[1], row));
    }
    if (t->op == OP_IS_NOT_NULL) return a->type != DB_NULL;
    if (t->op == OP_SUBQUERY) {
        db_value_t result;
        const db_instruction_t *ins;
        ins = code + t->operand[1];
        if (ins->value.u.query->kind == SOURCE_EXISTS) return db_auto_exists(ins->value.u.query, a);
        db_value_clear(&result);
        /* An error repeats in the interpreter, which reports it. */
        if (db_subquery(s, ins->value.u.query, a, ins->offset, &result) != DB_OK) return -1;
        return result.type == DB_BOOLEAN ? (int)result.u.basic.integer : 2;
    }
    b = fast_value(s, params, code + t->operand[1], row);
    c = t->op == OP_BETWEEN || t->op == OP_BETWEEN_SYMMETRIC ?
        fast_value(s, params, code + t->operand[2], row) : b;
    if (a->type == DB_NULL || b->type == DB_NULL || c->type == DB_NULL) {
        int x;
        /* x BETWEEN y AND z is x >= y AND x <= z: FALSE when the bound
         * that is not NULL fails already. SYMMETRIC's is NULL. */
        if (t->op != OP_BETWEEN || a->type == DB_NULL || (b->type == DB_NULL && c->type == DB_NULL)) return 2;
        x = b->type == DB_NULL ? fast_order(OP_LE, a, c, c) : fast_order(OP_GE, a, b, b);
        return x < 0 ? -1 : x ? 2 : 0;
    }
    return fast_order(t->op, a, b, c);
}

/* Three-valued logic over the terms, AND and OR stopping at a deciding
 * operand as the interpreter does: an operand after it is either one the
 * interpreter leaves unread too (plan.c marks an AND or OR whose later
 * operand could fail) or one that cannot fail. Arithmetic before it can
 * (a zero divisor, an overflow): a term the fast path cannot finish hands
 * the whole predicate back, so errors are raised as the interpreter
 * raises them. */
static int fast_node(db_stmt_t *s, const db_parameter_t *params, const db_instruction_t *code,
                     const db_fast_term_t *terms, size_t n, const db_value_t *row)
{
    const db_fast_term_t *t;
    int a, b, decide;
    t = &terms[n];
    if (t->op == OP_AND || t->op == OP_OR) {
        decide = t->op == OP_OR;
        a = fast_node(s, params, code, terms, t->operand[0], row);
        if (a < 0 || a == decide) return a;
        b = fast_node(s, params, code, terms, t->operand[1], row);
        if (b < 0 || b == decide) return b;
        return a == 2 || b == 2 ? 2 : a;
    }
    if (t->op == OP_NOT) {
        a = fast_node(s, params, code, terms, t->operand[0], row);
        return a < 0 || a == 2 ? a : !a;
    }
    return fast_term(s, params, code, t, row);
}

/* Collect the comparisons under nested op nodes; 0 when another node
 * (NOT, or the other connective) is in the way. */
static int chain_leaves(db_program_t *p, size_t n, int op)
{
    const db_fast_term_t *t;
    t = &p->fast[n];
    if (t->op == OP_AND || t->op == OP_OR) {
        if (t->op != op) return 0;
        return chain_leaves(p, t->operand[0], op) && chain_leaves(p, t->operand[1], op);
    }
    if (t->op == OP_NOT) return 0;
    p->fast_leaves[p->fast_leaf_count++] = n;
    return 1;
}

/* A column, parameter or literal as a fast_simple shape reads it. */
static int simple_leaf(db_program_t *p, const db_instruction_t *code, size_t pos, int k)
{
    if (code[pos].op == OP_COLUMN || code[pos].op == OP_PARAM) {
        p->simple_kind[k] = code[pos].op == OP_COLUMN ? 0 : 1;
        p->simple_leaf[k] = (unsigned int)code[pos].index;
        return code[pos].index <= UINT_MAX;
    }
    p->simple_kind[k] = 2;
    p->simple_leaf[k] = (unsigned int)pos;
    return code[pos].op == OP_LITERAL && pos <= UINT_MAX;
}

static void simple_outcomes(db_program_t *p, int op)
{
    p->simple_pass[0] = op == OP_NE || op == OP_LT || op == OP_LE;
    p->simple_pass[1] = op == OP_EQ || op == OP_LE || op == OP_GE;
    p->simple_pass[2] = op == OP_NE || op == OP_GT || op == OP_GE;
}

/* Whether a program's links are only those of an AND or OR that stops at
 * a deciding operand, which the fast terms do too; CASE, COALESCE and
 * subqueries keep it interpreted. */
static int links_of_logic(const db_program_t *p)
{
    const db_instruction_t *code;
    size_t i, n;
    code = (const db_instruction_t *)DB_VDATA(&p->code);
    n = DB_VSIZE(&p->code);
    for (i = 0; i < n; i++)
        if (code[i].op == OP_CASE || code[i].op == OP_SIMPLE_CASE || code[i].op == OP_EXTENDED_CASE ||
            code[i].op == OP_COALESCE || code[i].op == OP_SUBQUERY) return 0;
    return 1;
}

/* Recognize p's predicate once: the term tree, and the chain shape. */
static void fast_examine(db_program_t *p)
{
    int op;
    p->fast_count = 0;
    p->fast_chain = 0;
    p->fast_eager = 0;
    p->fast_simple = 0;
    p->fast_leaf_count = 0;
    p->fast_state = (p->links && !links_of_logic(p)) ||
                    fast_parse(p, ds_vec_size(&p->code), &p->fast_root) != 0 ? 2 : 1;
    if (p->prefilter) {
        if (!p->prefilter->fast_state) fast_examine(p->prefilter);
        if (p->prefilter->fast_simple == 1) p->fast_simple = 6;
        /* The interpreter runs with the prefilter first. */
        p->fast_state = 2;
        return;
    }
    if (p->fast_state != 1) return;
    op = p->fast[p->fast_root].op == OP_OR ? OP_OR : OP_AND;
    if (chain_leaves(p, p->fast_root, op)) p->fast_chain = op;
    else p->fast_leaf_count = 0;
    if (p->fast_leaf_count == 1) {
        const db_fast_term_t *t;
        const db_instruction_t *code;
        t = &p->fast[p->fast_leaves[0]];
        code = (const db_instruction_t *)DB_VDATA(&p->code);
        p->fast_simple = t->op >= OP_EQ && t->op <= OP_GE && !t->computed && code[t->operand[0]].op == OP_COLUMN &&
                         code[t->operand[1]].op != OP_COLUMN && simple_leaf(p, code, t->operand[0], 0) &&
                         simple_leaf(p, code, t->operand[1], 1);
        if (p->fast_simple) simple_outcomes(p, t->op);
        /* Two leaves' INTEGER arithmetic compared with a third leaf. */
        if (t->op >= OP_EQ && t->op <= OP_GE && t->computed && t->kind[0] != FAST_TEXT && t->kind[1] != FAST_TEXT &&
            (t->kind[0] == FAST_ARITH) != (t->kind[1] == FAST_ARITH)) {
            size_t at;
            int k;
            k = t->kind[0] == FAST_ARITH ? 0 : 1;
            at = t->operand[k];
            if (simple_leaf(p, code, at - 2, 0) && simple_leaf(p, code, at - 1, 1) &&
                simple_leaf(p, code, t->operand[1 - k], 2) && code[at].op <= 255) {
                p->fast_simple = 5;
                p->simple_arith = (unsigned char)code[at].op;
                p->simple_small = code[at].value.zone == DB_SMALL_RESULT;
                simple_outcomes(p, t->op);
                if (k) {
                    /* leaf op computed: the computed value compares mirrored. */
                    unsigned char swap;
                    swap = p->simple_pass[0];
                    p->simple_pass[0] = p->simple_pass[2];
                    p->simple_pass[2] = swap;
                }
            }
        }
        /* column BETWEEN two parameters or literals, in that order. */
        if (t->op == OP_BETWEEN && code[t->operand[0]].op == OP_COLUMN && code[t->operand[1]].op != OP_COLUMN &&
            code[t->operand[2]].op != OP_COLUMN && simple_leaf(p, code, t->operand[0], 0) &&
            simple_leaf(p, code, t->operand[1], 1) && simple_leaf(p, code, t->operand[2], 2)) p->fast_simple = 4;
        /* column LIKE a literal pattern of a shape like_match takes. */
        if (t->op == OP_LIKE && t->like_shape && code[t->operand[0]].op == OP_COLUMN) p->fast_simple = 2;
        /* column IN an uncorrelated query: its INTEGERs as bits. */
        if (t->op == OP_SUBQUERY && code[t->operand[0]].op == OP_COLUMN &&
            code[t->operand[1]].value.u.query->kind == SOURCE_ANY &&
            code[t->operand[1]].value.u.query->comparison == OP_EQ) p->fast_simple = 3;
    }
}

/* An AND or OR of comparisons, without recursion. */
static int fast_chain(db_stmt_t *s, const db_parameter_t *params, const db_program_t *p, const db_value_t *row)
{
    const db_instruction_t *code;
    size_t i;
    int r, x, decide;
    code = (const db_instruction_t *)DB_VDATA(&p->code);
    decide = p->fast_chain == OP_OR;
    r = !decide;
    for (i = 0; i < p->fast_leaf_count; i++) {
        x = fast_term(s, params, code, &p->fast[p->fast_leaves[i]], row);
        if (x == decide) return x;
        else if (x < 0) {
            if (p->fast_eager) return -1;
            r = -1;
        } else if (x == 2 && r != decide && r >= 0) r = 2;
    }
    return r;
}

/* As fast_node, with every term that reads an outer reference or a
 * variable a wildcard (3) that may take any value: 0 when the row fails
 * whatever the wildcards hold, 2 when it can be UNKNOWN at best. */
static int wild_node(db_stmt_t *s, const db_parameter_t *params, const db_instruction_t *code,
                     const db_fast_term_t *terms, size_t n, const db_value_t *row)
{
    const db_fast_term_t *t;
    int a, b;
    t = &terms[n];
    if (t->op == OP_AND || t->op == OP_OR) {
        a = wild_node(s, params, code, terms, t->operand[0], row);
        if (a == (t->op == OP_OR)) return a;
        b = wild_node(s, params, code, terms, t->operand[1], row);
        if (b == (t->op == OP_OR)) return b;
        if (t->op == OP_AND) return a == 2 || b == 2 ? 2 : a == 3 || b == 3 ? 3 : 1;
        return a == 3 || b == 3 ? 3 : a == 2 || b == 2 ? 2 : 0;
    }
    if (t->op == OP_NOT) {
        a = wild_node(s, params, code, terms, t->operand[0], row);
        return a == 0 ? 1 : a == 1 ? 0 : a;
    }
    if (t->wild) return 3;
    a = fast_term(s, params, code, t, row);
    return a < 0 ? 3 : a;
}

int db_may_pass(db_stmt_t *s, db_program_t *p, const db_value_t *row)
{
    int pass;
    if (!p->fast_state) fast_examine(p);
    /* Rows an eager predicate drops might raise its errors: keep them. */
    if (p->fast_state != 1 || p->fast_eager) return 1;
    if (p->fast_chain == OP_AND) {
        /* Every comparison without a wildcard must hold. */
        const db_instruction_t *code;
        const db_fast_term_t *t;
        size_t i;
        code = (const db_instruction_t *)DB_VDATA(&p->code);
        for (i = 0; i < p->fast_leaf_count; i++) {
            t = &p->fast[p->fast_leaves[i]];
            if (t->wild) continue;
            pass = fast_term(s, (const db_parameter_t *)DB_VDATA(&s->parameters), code, t, row);
            if (pass == 0 || pass == 2) return 0;
        }
        return 1;
    }
    pass = wild_node(s, (const db_parameter_t *)DB_VDATA(&s->parameters),
                     (const db_instruction_t *)DB_VDATA(&p->code), p->fast, p->fast_root, row);
    return pass == 1 || pass == 3;
}

/* Whether p is an AND of fast comparisons in which the only term reading
 * outside the row is column = the outer slot: db_must_pass then decides
 * the others for a row exactly, or says it cannot. */
int db_auto_filter_exact(db_program_t *p, size_t column, size_t slot)
{
    const db_instruction_t *code, *a, *b;
    const db_fast_term_t *t;
    size_t i, wild;
    if (!p) return 0;
    if (!p->fast_state) fast_examine(p);
    if (p->fast_state != 1 || p->fast_eager || p->fast_chain != OP_AND) return 0;
    code = (const db_instruction_t *)DB_VDATA(&p->code);
    for (i = wild = 0; i < p->fast_leaf_count; i++) {
        t = &p->fast[p->fast_leaves[i]];
        if (!t->wild) continue;
        if (wild++ || t->op != OP_EQ || t->computed) return 0;
        a = code + t->operand[0];
        b = code + t->operand[1];
        if (a->op != OP_COLUMN) { const db_instruction_t *swap = a; a = b; b = swap; }
        if (a->op != OP_COLUMN || a->index != column || b->op != OP_OUTER || b->index != slot) return 0;
    }
    return wild == 1;
}

/* For a program db_auto_filter_exact accepts: 1 when every term but the
 * outer equality holds for row, 0 when one does not, -1 when one is
 * undecided here (another type: the interpreter would decide). */
int db_must_pass(db_stmt_t *s, db_program_t *p, const db_value_t *row)
{
    const db_instruction_t *code;
    const db_fast_term_t *t;
    size_t i;
    int pass, undecided;
    code = (const db_instruction_t *)DB_VDATA(&p->code);
    undecided = 0;
    for (i = 0; i < p->fast_leaf_count; i++) {
        t = &p->fast[p->fast_leaves[i]];
        if (t->wild) continue;
        pass = fast_term(s, (const db_parameter_t *)DB_VDATA(&s->parameters), code, t, row);
        if (pass == 0 || pass == 2) return 0;
        if (pass < 0) undecided = 1;
    }
    return undecided ? -1 : 1;
}

/* Leaf k of a fast_simple shape: a parameter or a literal (kind 1 or 2). */
#define SIMPLE_OPERAND(k) (p->simple_kind[k] == 1 ? \
                           &((const db_parameter_t *)DB_VDATA(&s->parameters))[p->simple_leaf[k]].value : \
                           &((const db_instruction_t *)DB_VDATA(&p->code))[p->simple_leaf[k]].value)

db_status_t db_test(db_stmt_t *s, db_program_t *p, const db_value_t *row)
{
    if (p->fast_simple == 1) {
        const db_value_t *a, *b;
        a = row + p->simple_leaf[0];
        b = SIMPLE_OPERAND(1);
        if (a->type == DB_INTEGER && b->type == DB_INTEGER) {
            long x, y;
            x = a->u.basic.integer;
            y = b->u.basic.integer;
            return p->simple_pass[(x > y) - (x < y) + 1] ? DB_ROW : DB_DONE;
        }
        /* Unpadded strings are equal when their bytes are: = and <> only. */
        if (p->simple_pass[0] == p->simple_pass[2] && a->type == DB_TEXT && b->type == DB_TEXT &&
            !a->u.basic.integer && !b->u.basic.integer) {
            const unsigned char *x, *y;
            size_t n, i;
            int eq;
            n = a->u.basic.text.size;
            eq = n == b->u.basic.text.size;
            if (eq && n) {
                /* Words, then bytes: no call, so no frame for the others. */
                x = (const unsigned char *)a->u.basic.text.data;
                y = (const unsigned char *)b->u.basic.text.data;
                i = 0;
                if (x[0] == y[0])
                    while (i + sizeof(unsigned long) <= n) {
                        unsigned long u, v;
                        memcpy(&u, x + i, sizeof(u));
                        memcpy(&v, y + i, sizeof(v));
                        if (u != v) break;
                        i += sizeof(u);
                    }
                while (i < n && x[i] == y[i]) i++;
                eq = i == n;
            }
            return eq == p->simple_pass[1] ? DB_ROW : DB_DONE;
        }
    } else if (p->fast_simple == 4) {
        const db_value_t *a, *b, *c;
        a = row + p->simple_leaf[0];
        b = SIMPLE_OPERAND(1);
        c = SIMPLE_OPERAND(2);
        if (a->type == DB_INTEGER && b->type == DB_INTEGER && c->type == DB_INTEGER)
            return b->u.basic.integer <= a->u.basic.integer && a->u.basic.integer <= c->u.basic.integer ?
                   DB_ROW : DB_DONE;
    } else if (p->fast_simple == 6) {
        /* The prefilter is a fast_simple 1 shape: rows it rejects run
         * nothing else. */
        const db_program_t *q;
        const db_value_t *a, *b;
        q = p->prefilter;
        a = row + q->simple_leaf[0];
        b = q->simple_kind[1] == 1 ? &((const db_parameter_t *)DB_VDATA(&s->parameters))[q->simple_leaf[1]].value :
            &((const db_instruction_t *)DB_VDATA(&q->code))[q->simple_leaf[1]].value;
        if (a->type == DB_INTEGER && b->type == DB_INTEGER) {
            long x, y;
            x = a->u.basic.integer;
            y = b->u.basic.integer;
            if (!q->simple_pass[(x > y) - (x < y) + 1]) return DB_DONE;
        }
    } else if (p->fast_simple == 5) {
        /* As fast_compute computes it: overflow, a zero divisor and the
         * like go to the interpreter, which raises the error. */
        const db_value_t *x, *y, *z;
        long a, b, r;
        int ok;
        x = p->simple_kind[0] ? SIMPLE_OPERAND(0) : row + p->simple_leaf[0];
        y = p->simple_kind[1] ? SIMPLE_OPERAND(1) : row + p->simple_leaf[1];
        z = p->simple_kind[2] ? SIMPLE_OPERAND(2) : row + p->simple_leaf[2];
        if (x->type == DB_INTEGER && y->type == DB_INTEGER && z->type == DB_INTEGER) {
            a = x->u.basic.integer;
            b = y->u.basic.integer;
            r = 0;
            ok = 0;
            switch (p->simple_arith) {
#if LONG_MAX > 2147483647L
            case OP_ADD: r = a + b; ok = 1; break;
            case OP_SUB: r = a - b; ok = 1; break;
            case OP_MUL: r = a * b; ok = 1; break;
#endif
            case OP_DIV:
                ok = TRUNCATING_DIVISION && b != 0 && !(a == DB_INTEGER_MIN && b == -1);
                if (ok) r = a / b;
                break;
            case OP_REM: case OP_MOD:
                ok = TRUNCATING_DIVISION && b != 0 && b != -1;
                if (ok) r = a % b;
                break;
            default: break;
            }
            if (ok && ((r >= -32768L && r <= 32767L) ||
                       (r >= DB_INTEGER_MIN && r <= DB_INTEGER_MAX && !p->simple_small))) {
                b = z->u.basic.integer;
                return p->simple_pass[(r > b) - (r < b) + 1] ? DB_ROW : DB_DONE;
            }
        }
    }
    return db_test_program(s, p, row);
}

/* Whether worker threads may decide p for rows (db_fast_decide): its
 * fast shapes and terms read the row, constants and parameters only, with
 * no subquery to run; so does its prefilter. Examines p (the caller's
 * thread, before any worker starts). */
size_t db_test_cost(db_program_t *p)
{
    if (!p) return 0;
    if (!p->fast_state) fast_examine(p);
    return p->fast_state == 1 ? 3 * p->fast_count : ds_vec_size(&p->code);
}

int db_fast_pure(db_program_t *p)
{
    size_t i;
    const db_instruction_t *code;
    if (!p) return 0;
    if (p->prefilter && !db_fast_pure(p->prefilter)) return 0;
    if (p->fast_simple == 3) return 0;
    /* An outer query's values or a variable change between scans the
     * marks would outlive. */
    code = (const db_instruction_t *)DB_VDATA(&p->code);
    for (i = 0; i < DB_VSIZE(&p->code); i++)
        if (code[i].op == OP_OUTER || code[i].op == OP_VARIABLE) return 0;
    if (!p->fast_state) fast_examine(p);
    if (p->fast_state == 1) {
        for (i = 0; i < p->fast_count; i++)
            if (p->fast[i].op == OP_SUBQUERY) return 0;
        return 1;
    }
    return p->fast_simple == 1 || p->fast_simple == 2 || p->fast_simple == 4;
}

/* p for a row without side effects, as db_test's fast paths decide it:
 * 1 passes, 0 does not, -1 for db_test (the interpreter) to decide. Safe
 * beside other threads deciding other rows once db_fast_pure said so. */
int db_fast_decide(db_stmt_t *s, db_program_t *p, const db_value_t *row)
{
    const db_instruction_t *code;
    int pass;
    if (p->fast_simple == 1) {
        const db_value_t *a, *b;
        a = row + p->simple_leaf[0];
        b = SIMPLE_OPERAND(1);
        if (a->type == DB_INTEGER && b->type == DB_INTEGER) {
            long x, y;
            x = a->u.basic.integer;
            y = b->u.basic.integer;
            return p->simple_pass[(x > y) - (x < y) + 1] ? 1 : 0;
        }
    } else if (p->fast_simple == 4) {
        const db_value_t *a, *b, *c;
        a = row + p->simple_leaf[0];
        b = SIMPLE_OPERAND(1);
        c = SIMPLE_OPERAND(2);
        if (a->type == DB_INTEGER && b->type == DB_INTEGER && c->type == DB_INTEGER)
            return b->u.basic.integer <= a->u.basic.integer && a->u.basic.integer <= c->u.basic.integer;
    }
    if (p->prefilter) {
        pass = db_fast_decide(s, p->prefilter, row);
        if (pass <= 0) return pass;
    }
    code = (const db_instruction_t *)DB_VDATA(&p->code);
    if (p->fast_simple == 2) {
        const db_fast_term_t *t;
        const db_value_t *a, *b;
        t = &p->fast[p->fast_leaves[0]];
        a = row + code[t->operand[0]].index;
        if (a->type == DB_TEXT) {
            b = &code[t->operand[1]].value;
            return like_match(t->like_shape, t->like_x, t->like_y, a->u.basic.text.data, a->u.basic.text.size,
                              b->u.basic.text.data, b->u.basic.text.size);
        }
    }
    if (p->fast_state != 1) return -1;
    if (p->fast_leaf_count == 1)
        pass = fast_term(s, (const db_parameter_t *)DB_VDATA(&s->parameters), code, &p->fast[p->fast_leaves[0]], row);
    else if (p->fast_chain)
        pass = fast_chain(s, (const db_parameter_t *)DB_VDATA(&s->parameters), p, row);
    else
        pass = fast_node(s, (const db_parameter_t *)DB_VDATA(&s->parameters), code, p->fast, p->fast_root, row);
    return pass == 1 ? 1 : pass == 0 || pass == 2 ? 0 : -1;
}

#undef SIMPLE_OPERAND

/* A parameter's or a literal's value. */
static const db_value_t *constant_operand(db_stmt_t *s, const db_instruction_t *ins)
{
    if (ins->op == OP_PARAM) return &((const db_parameter_t *)DB_VDATA(&s->parameters))[ins->index].value;
    return ins->op == OP_LITERAL ? &ins->value : NULL;
}

/* lead for column op y, with the outcomes by sign of cell - y. */
static int lead_comparison(db_leading_t *out, size_t column, long y, const unsigned char *pass, int decides)
{
    long low, high;
    int below, equal, above;
    out->column = column;
    out->value = y;
    memcpy(out->pass, pass, 3);
    out->decides = decides;
    below = pass[0];
    equal = pass[1];
    above = pass[2];
    out->ranged = !(below && above) && !(!below && !equal && y == LONG_MAX) && !(!above && !equal && y == LONG_MIN);
    low = below ? LONG_MIN : equal ? y : y < LONG_MAX ? y + 1 : 0;
    high = above ? LONG_MAX : equal ? y : y > LONG_MIN ? y - 1 : 0;
    out->low = (unsigned long)low;
    out->span = (unsigned long)high - (unsigned long)low;
    return 1;
}

/* lead for column BETWEEN low AND high, both INTEGERs. */
static int lead_between(db_leading_t *out, size_t column, long low, long high, int decides)
{
    static const unsigned char never[3] = {0, 0, 0};
    if (low > high) {
        /* No INTEGER passes: an empty range, as pass says. */
        lead_comparison(out, column, 0, never, decides);
        out->ranged = 0;
        return 1;
    }
    lead_comparison(out, column, low, never, decides);
    out->pass[0] = 0;
    out->pass[1] = out->pass[2] = 1;      /* Unused when ranged. */
    out->ranged = 1;
    out->low = (unsigned long)low;
    out->span = (unsigned long)high - (unsigned long)low;
    return 1;
}

/* A comparison of a column with an INTEGER parameter or literal that a
 * row must pass for p to pass it: p's only one (decides is then 1: an
 * INTEGER cell it passes passes p), a conjunct of an AND of comparisons,
 * or one of the prefilter's. 0 when p has none now. */
int db_test_leading(db_stmt_t *s, db_program_t *p, db_leading_t *out)
{
    const db_instruction_t *code;
    const db_value_t *b, *c;
    size_t i;
    if (!p->fast_state) fast_examine(p);
    if (p->prefilter) {
        if (!db_test_leading(s, p->prefilter, out)) return 0;
        out->decides = 0;
        return 1;
    }
    code = (const db_instruction_t *)DB_VDATA(&p->code);
    if (p->fast_simple == 1 || p->fast_simple == 4) {
        b = p->simple_kind[1] == 1 ? &((const db_parameter_t *)DB_VDATA(&s->parameters))[p->simple_leaf[1]].value :
            &code[p->simple_leaf[1]].value;
        if (b->type != DB_INTEGER) return 0;
        if (p->fast_simple == 1) return lead_comparison(out, p->simple_leaf[0], b->u.basic.integer, p->simple_pass, 1);
        c = p->simple_kind[2] == 1 ? &((const db_parameter_t *)DB_VDATA(&s->parameters))[p->simple_leaf[2]].value :
            &code[p->simple_leaf[2]].value;
        if (c->type != DB_INTEGER) return 0;
        return lead_between(out, p->simple_leaf[0], b->u.basic.integer, c->u.basic.integer, 1);
    }
    /* Under fast_eager a term before the deciding one may raise an error. */
    if (p->fast_state != 1 || p->fast_chain != OP_AND || p->fast_eager) return 0;
    for (i = 0; i < p->fast_leaf_count; i++) {
        const db_fast_term_t *t;
        const db_instruction_t *x, *y;
        unsigned char pass[3];
        int op;
        t = &p->fast[p->fast_leaves[i]];
        if (t->computed || t->wild) continue;
        if (t->op == OP_BETWEEN) {
            x = &code[t->operand[0]];
            b = constant_operand(s, &code[t->operand[1]]);
            c = constant_operand(s, &code[t->operand[2]]);
            if (x->op != OP_COLUMN || !b || !c || b->type != DB_INTEGER || c->type != DB_INTEGER) continue;
            return lead_between(out, x->index, b->u.basic.integer, c->u.basic.integer, 0);
        }
        if (t->op < OP_EQ || t->op > OP_GE) continue;
        x = &code[t->operand[0]];
        y = &code[t->operand[1]];
        op = t->op;
        if (x->op != OP_COLUMN) {
            /* constant op column: column op' constant. */
            const db_instruction_t *swap;
            swap = x;
            x = y;
            y = swap;
            op = op == OP_LT ? OP_GT : op == OP_GT ? OP_LT : op == OP_LE ? OP_GE : op == OP_GE ? OP_LE : op;
        }
        b = constant_operand(s, y);
        if (x->op != OP_COLUMN || !b || b->type != DB_INTEGER) continue;
        pass[0] = op == OP_NE || op == OP_LT || op == OP_LE;
        pass[1] = op == OP_EQ || op == OP_LE || op == OP_GE;
        pass[2] = op == OP_NE || op == OP_GT || op == OP_GE;
        return lead_comparison(out, x->index, b->u.basic.integer, pass, 0);
    }
    return 0;
}

/* Extern so that db_test stays a small frame for its common case. */
db_status_t db_test_program(db_stmt_t *s, db_program_t *p, const db_value_t *row)
{
    const db_instruction_t *code;
    db_value_t value;
    db_status_t status;
    int pass;
    if (p->prefilter) {
        /* The conjuncts without subqueries decide most rows. */
        status = db_test(s, p->prefilter, row);
        if (status != DB_ROW) return status;
    }
    if (p->fast_simple == 3) {
        const db_fast_term_t *t;
        const db_derived_t *d;
        const db_value_t *a;
        code = (const db_instruction_t *)DB_VDATA(&p->code);
        t = &p->fast[p->fast_leaves[0]];
        d = code[t->operand[1]].value.u.query;
        a = row + code[t->operand[0]].index;
        /* Without a match the answer is FALSE or UNKNOWN: no row. */
        if (d->ready && d->int_bits && a->type == DB_INTEGER)
            return db_int_member(d, a->u.basic.integer) ? DB_ROW : DB_DONE;
    } else if (p->fast_simple == 2) {
        const db_fast_term_t *t;
        const db_value_t *a, *b;
        code = (const db_instruction_t *)DB_VDATA(&p->code);
        t = &p->fast[p->fast_leaves[0]];
        a = row + code[t->operand[0]].index;
        if (a->type == DB_TEXT) {
            b = &code[t->operand[1]].value;
            return like_match(t->like_shape, t->like_x, t->like_y, a->u.basic.text.data, a->u.basic.text.size,
                              b->u.basic.text.data, b->u.basic.text.size) ? DB_ROW : DB_DONE;
        }
    }
    if (!p->fast_state) fast_examine(p);
    if (p->fast_state == 1) {
        if (p->fast_leaf_count == 1)
            pass = fast_term(s, (const db_parameter_t *)DB_VDATA(&s->parameters),
                             (const db_instruction_t *)DB_VDATA(&p->code), &p->fast[p->fast_leaves[0]], row);
        else if (p->fast_chain)
            pass = fast_chain(s, (const db_parameter_t *)DB_VDATA(&s->parameters), p, row);
        else {
            code = (const db_instruction_t *)DB_VDATA(&p->code);
            pass = fast_node(s, (const db_parameter_t *)DB_VDATA(&s->parameters), code, p->fast, p->fast_root,
                             row);
        }
        if (pass >= 0) return pass == 1 ? DB_ROW : DB_DONE;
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

/* The collation a character string result carries (6.31, 9.5): COLLATE's
 * own; the operands' strongest for operators that keep their operands'
 * characters (concatenation, substrings, case mapping, trims, choices
 * among them); none for the rest. */
static short result_collation(const db_instruction_t *ins, const db_value_t *args, size_t n, short zone)
{
    size_t i;
    int tag, pick;
    /* A label chosen among the operands keeps its type's position, and a
     * range made by a cast or a function its range's collation. */
    if ((zone & 0x6000) == DB_ENUM_TAG) return zone;
    if ((zone & 0x7F00) == DB_COLLATE_TAG && (zone & 0x7F) > DB_COLLATE_RANGE) return zone;
    switch (ins->op) {
    case OP_COLLATE: return zone;
    case OP_PIPE: case OP_CONCAT: case OP_CONCAT_WS: case OP_UPPER: case OP_LOWER: case OP_SUBSTRING:
    case OP_TRIM: case OP_LTRIM: case OP_RTRIM: case OP_REPLACE: case OP_LPAD: case OP_RPAD: case OP_LEFT:
    case OP_RIGHT: case OP_REVERSE: case OP_REPEAT: case OP_INITCAP: case OP_TRANSLATE: case OP_OVERLAY:
    case OP_NULLIF: case OP_GREATEST: case OP_LEAST: case OP_NORMALIZE: case OP_SPLIT_PART:
        pick = 0;
        for (i = 0; i < n; i++) {
            tag = db_collation_tag(&args[i]);
            /* A range's text in a string function is text; the one NULLIF,
             * GREATEST or LEAST chooses stays a range. */
            if ((tag & 0x7F) > DB_COLLATE_RANGE && ins->op != OP_NULLIF && ins->op != OP_GREATEST &&
                ins->op != OP_LEAST) tag = 0;
            if (tag && (!pick || ((tag & DB_COLLATE_EXPLICIT) && !(pick & DB_COLLATE_EXPLICIT)))) pick = tag;
        }
        return pick ? (short)(DB_COLLATE_TAG | pick) : 0;
    default:
        return 0;
    }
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
            int cmp;
            status = eval_branch(s, p, row, child, base, &value);
            if (status != DB_OK) return status;
            cmp = 1;
            if (ins->op != OP_CASE && test.type != DB_NULL && value.type != DB_NULL) {
                status = db_compare_zoned(s->db, &test, &value, ins->offset, &cmp);
                if (status != DB_OK) return status;
            }
            match = ins->op == OP_CASE ? value.type == DB_BOOLEAN && value.u.basic.integer : !cmp;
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
        if ((ins->op == OP_AND || ins->op == OP_OR) && ins->index && value.type == DB_BOOLEAN &&
            (value.u.basic.integer != 0) == (ins->op == OP_OR)) {
            /* FALSE AND x, TRUE OR x: x stays unread. */
            db_value_clear(out);
            out->type = DB_BOOLEAN;
            out->u.basic.integer = ins->op == OP_OR;
            return DB_OK;
        }
        args[n++] = value;
        child = p->links[child].sibling;
    }
    if (ins->op == OP_COALESCE) { db_value_clear(out); return DB_OK; }
    status = ins->op >= OP_ABS ? db_scalar(s, ins, args, out) :
             db_apply(s->db, ins->op, args, &args[n-1], ins->offset, out);
    if (status == DB_OK && ins->value.zone == DB_SMALL_RESULT) status = small_result(s->db, ins, out);
    if (status == DB_OK && out->type == DB_TEXT) out->zone = result_collation(ins, args, n, out->zone);
    return status;
}

static db_status_t eval_branch(db_stmt_t *s, const db_program_t *p, const db_value_t *row,
                               size_t pc, size_t base, db_value_t *out)
{
    const db_instruction_t *ins;
    db_status_t status;
    status = eval_node(s,p,row,pc,base,out);
    if (status == DB_OK) {
        ins = (const db_instruction_t *)ds_vec_at((ds_vec_t *)&p->code,pc);
        status = db_widen_zoned(s->db, out, ins->result_type, ins->offset);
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

static int integer_op(db_op_t op, size_t arity, int lazy)
{
    if (op == OP_COLUMN || op == OP_LITERAL || op == OP_PARAM || op == OP_OUTER || op == OP_VARIABLE) return 1;
    /* Cells of the row being evaluated, as db_eval reads them, and the
     * group's aggregates. */
    if (op == OP_SET_FIELD || op == OP_GROUP || op == OP_WINDOW || op == OP_SLOT || op == OP_OUTPUT ||
        op == OP_AGG) return 1;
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
    if (ins->op == OP_COLUMN || ins->op == OP_SET_FIELD || ins->op == OP_GROUP || ins->op == OP_WINDOW ||
        ins->op == OP_SLOT || ins->op == OP_OUTPUT) x = row + ins->index;
    else if (ins->op == OP_AGG) x = s->aggregate_values + ins->index;
    else if (ins->op == OP_PARAM) x = &((const db_parameter_t *)DB_VDATA(&s->parameters))[ins->index].value;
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
                *status = db_fail(s->db, DB_RANGE, ins->offset, "integer out of range");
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
                *status = db_fail(s->db, DB_RANGE, ins->offset, "integer out of range");
                return 1;
            }
            v[0] = -a;
        }
    }
    if (ins->value.zone == DB_SMALL_RESULT && t[0] == DB_INTEGER && (v[0] < -32768L || v[0] > 32767L)) {
        *status = db_fail(s->db, DB_RANGE, ins->offset, "smallint out of range");
        return 1;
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
            /* Past SMALLINT's range integer_apply raises the error. */
            if (done && (r < -32768L || r > 32767L) && ins->value.zone == DB_SMALL_RESULT) done = 0;
            if (done) {
                top--;
                v[top - 1] = r;
                t[top - 1] = (unsigned char)(ins->op >= OP_EQ ? DB_BOOLEAN : DB_INTEGER);
                continue;
            }
        }
        if (ins->op == OP_MOD && ins->index == 2 && t[top - 1] == DB_INTEGER && t[top - 2] == DB_INTEGER &&
            ins->result_type == DB_INTEGER && TRUNCATING_DIVISION && v[top - 1] != 0 && v[top - 1] != -1) {
            /* MOD of two INTEGERs, which cannot overflow here. */
            top--;
            v[top - 1] %= v[top];
            continue;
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
        if (!n && (ins->op == OP_AND || ins->op == OP_OR) && ins->index && types[0] == DB_BOOLEAN &&
            (args[0] != 0) == (ins->op == OP_OR)) {
            /* FALSE AND x, TRUE OR x: x stays unread, as in eval_node. */
            *v = args[0];
            *t = DB_BOOLEAN;
            return (int)DB_BOOLEAN == ins->result_type;
        }
    }
    if (!integer_apply(s, ins, args, types, status)) return 0;
    *v = args[0];
    *t = types[0];
    return 1;
}

/* 1 when *out holds the result or *status an error; 0 when the general
 * interpreter must evaluate the program. */
/* INTEGER programs compiled once to register operations: each operator
 * reads its operands (registers, columns, parameters or literals)
 * directly, CASE and COALESCE become jumps, and the common operators on
 * two INTEGERs run inline. Every other step is integer_apply's, and the
 * checks are integer_range's and integer_node's, so the results, errors
 * and hand-backs to the general interpreter are theirs. The leaves' and
 * operators' declared types are checked when compiling, so a retyped
 * program (db_check_program) compiles again.
 *
 * Every operand is a value at a byte offset from one of four bases (the
 * registers, the row, the code for literals and the parameters), so
 * reading one does not depend on its kind; other leaves load into a
 * register where they occur. A comparison that only decides a WHEN jumps
 * itself; a THEN value moves and jumps in one step; and an operator on
 * two leaves that code run on every path already computed reads that
 * register instead. */
enum { RM_REG, RM_COLUMN, RM_CONST, RM_PARAM, RM_LEAF };
enum {
    RC_UNARY, RC_BINARY, RC_MOVE, RC_MOVE_JUMP, RC_JUMP_FALSE, RC_JUMP_UNEQUAL, RC_JUMP_NOT_NULL, RC_JUMP,
    RC_CHECK, RC_CMP_JUMP, RC_LEAF,
    /* Two INTEGERs whose result has the operator's declared type, inline;
     * other operands as RC_BINARY. */
    RC_ADD, RC_SUB, RC_MUL, RC_DIV, RC_REM,
    RC_ADD16, RC_SUB16, RC_MUL16, RC_DIV16, /* ... of SMALLINTs (DB_SMALL_RESULT): within its range. */
    RC_EQ, RC_NE, RC_LT, RC_LE, RC_GT, RC_GE,
    RC_NULLIF,                     /* NULLIF of INTEGERs, as integer_apply computes it. */
    RC_AND2, RC_OR2,               /* AND and OR of BOOLEANs (or NULL), as integer_apply computes them. */
    /* A comparison of two INTEGERs that jumps when it is not TRUE; other
     * operands as RC_CMP_JUMP. */
    RC_JEQ, RC_JNE, RC_JLT, RC_JLE, RC_JGT, RC_JGE,
    /* Branch-free CASE and COALESCE: the register takes operand c when
     * the comparison of a and b is TRUE (RC_SCMP through integer_apply),
     * when a is TRUE, when a and b are equal (a simple CASE), or when
     * the register is NULL. */
    RC_SEQ, RC_SNE, RC_SLT, RC_SLE, RC_SGT, RC_SGE, RC_SCMP, RC_STRUE, RC_SSAME, RC_IFNULL,
    /* An AND or OR stopping at a deciding operand: a jump past the later
     * operand when register a is FALSE (AND) or TRUE (OR). */
    RC_AND_JUMP, RC_OR_JUMP
};
#define REG_LIMIT 64
#define REG_SHARED 16

typedef struct db_reg_operand {
    unsigned char mode;
    unsigned char type;            /* RM_CONST: the literal's type. */
    unsigned char want;            /* RM_COLUMN, RM_PARAM, RM_LEAF: the type a non-NULL value must have. */
    unsigned char check;           /* RM_COLUMN, RM_PARAM: the value's type is checked against want. */
    size_t index;                  /* Register, column or parameter. */
    size_t pc;                     /* RM_CONST, RM_LEAF: the leaf's instruction. */
    size_t offset;                 /* The value's byte offset from its kind's base. */
    long value;                    /* RM_CONST. */
} db_reg_operand_t;

typedef struct db_reg_op {
    unsigned char code;
    size_t pc;                     /* The operation's instruction. */
    size_t dst, target;
    db_reg_operand_t a, b, c;
} db_reg_op_t;

typedef struct db_reg_program {
    size_t count;
    size_t result;                 /* The register holding the value. */
    db_reg_op_t ops[REG_LIMIT];
} db_reg_program_t;

typedef struct db_reg_build {
    const db_program_t *p;
    const db_instruction_t *code;
    db_reg_program_t *rp;
    size_t registers;
    int failed;
    int level;                     /* Inside how many conditional parts. */
    size_t shared[REG_SHARED], shared_count; /* Ops every path runs. */
    /* Per register: the type its values have when not NULL, or 0. */
    unsigned char rtype[REG_LIMIT];
    db_reg_op_t scratch[REG_LIMIT]; /* reg_select's copy of a CASE. */
} db_reg_build_t;

static size_t reg_emit(db_reg_build_t *b, unsigned char code, size_t pc, int value)
{
    db_reg_op_t *op;
    if (b->rp->count == REG_LIMIT || (value && b->registers == REG_LIMIT)) { b->failed = 1; return 0; }
    op = &b->rp->ops[b->rp->count];
    memset(op, 0, sizeof(*op));
    op->code = code;
    op->pc = pc;
    op->dst = value ? b->registers++ : 0;
    if (value) b->rtype[op->dst] = 0;
    return b->rp->count++;
}

static db_reg_operand_t reg_register(size_t index)
{
    db_reg_operand_t o;
    memset(&o, 0, sizeof(o));
    o.mode = RM_REG;
    o.index = index;
    o.offset = index * sizeof(db_value_t);
    return o;
}

static db_reg_operand_t reg_leaf(db_reg_build_t *b, size_t pc)
{
    const db_instruction_t *ins;
    db_reg_operand_t o;
    ins = b->code + pc;
    memset(&o, 0, sizeof(o));
    o.pc = pc;
    o.index = ins->index;
    /* No value has type 255: then only NULL passes, as in integer_range. */
    o.want = (unsigned char)(ins->result_type == DB_INTEGER || ins->result_type == DB_BOOLEAN ?
                             ins->result_type : 255);
    if (ins->op == OP_COLUMN || ins->op == OP_SET_FIELD || ins->op == OP_GROUP || ins->op == OP_WINDOW ||
        ins->op == OP_SLOT || ins->op == OP_OUTPUT) {
        o.mode = RM_COLUMN;
        o.check = 1;
        o.offset = ins->index * sizeof(db_value_t);
    } else if (ins->op == OP_PARAM) {
        o.mode = RM_PARAM;
        o.check = 1;
        o.offset = ins->index * sizeof(db_parameter_t) + offsetof(db_parameter_t, value);
    } else if (ins->op == OP_LITERAL) {
        /* integer_leaf and integer_range would hand any other literal back. */
        if ((ins->value.type != DB_NULL && ins->value.type != DB_INTEGER && ins->value.type != DB_BOOLEAN) ||
            (ins->value.type != DB_NULL && (int)ins->value.type != ins->result_type)) b->failed = 1;
        o.mode = RM_CONST;
        o.type = (unsigned char)ins->value.type;
        o.value = ins->value.u.basic.integer;
        o.offset = pc * sizeof(db_instruction_t) + offsetof(db_instruction_t, value);
    } else {
        /* Any other leaf loads into a register where it occurs. */
        size_t op;
        o.mode = RM_LEAF;
        op = reg_emit(b, RC_LEAF, pc, 1);
        if (b->failed) return reg_register(0);
        b->rp->ops[op].a = o;
        if (o.want != 255) b->rtype[b->rp->ops[op].dst] = o.want;
        return reg_register(b->rp->ops[op].dst);
    }
    return o;
}

/* An operand whose INTEGER value needs no check against its declared type. */
static int reg_plain(const db_reg_operand_t *o)
{
    return !o->check || o->want == DB_INTEGER;
}

/* An operand whose values are NULL or of the type. */
static int reg_typed(const db_reg_build_t *b, const db_reg_operand_t *o, int type)
{
    if (o->mode == RM_CONST) return o->type == DB_NULL || (int)o->type == type;
    if (o->mode == RM_REG) return (int)b->rtype[o->index] == type;
    return o->check && (int)o->want == type;
}

static int reg_same_leaf(const db_reg_operand_t *x, const db_reg_operand_t *y)
{
    if (x->mode != y->mode || x->mode == RM_REG) return 0;
    if (x->mode == RM_CONST) return x->type == y->type && x->value == y->value;
    if (x->mode == RM_LEAF) return x->pc == y->pc;
    return x->index == y->index && x->want == y->want;
}

/* An operator on its operands, which the caller compiled. */
static db_reg_operand_t reg_operator(db_reg_build_t *b, size_t pc, const db_reg_operand_t *args, size_t n)
{
    const db_instruction_t *ins;
    const db_reg_op_t *seen;
    size_t op, i;
    unsigned char code;
    if (n < 1 || n > 2) { b->failed = 1; return reg_register(0); }
    ins = b->code + pc;
    code = n == 1 ? RC_UNARY : RC_BINARY;
    if (n == 2 && (!reg_plain(&args[0]) || !reg_plain(&args[1]))) {
    } else if (n == 2 && ins->op >= OP_EQ && ins->op <= OP_GE && ins->result_type == DB_BOOLEAN)
        code = (unsigned char)(RC_EQ + (ins->op - OP_EQ));
    else if (n == 2 && ins->result_type == DB_INTEGER) {
        int small;
        small = ins->value.zone == DB_SMALL_RESULT;
        switch (ins->op) {
#if LONG_MAX > 2147483647L
        case OP_ADD: code = small ? RC_ADD16 : RC_ADD; break;
        case OP_SUB: code = small ? RC_SUB16 : RC_SUB; break;
        case OP_MUL: code = small ? RC_MUL16 : RC_MUL; break;
#endif
        case OP_DIV: code = small ? RC_DIV16 : RC_DIV; break;
        case OP_REM: code = RC_REM; break;
        case OP_MOD: if (ins->index == 2) code = RC_REM; break;
        case OP_NULLIF: if (ins->index == 2) code = RC_NULLIF; break;
        default: break;
        }
    } else if (n == 2 && (ins->op == OP_AND || ins->op == OP_OR) && ins->result_type == DB_BOOLEAN)
        code = ins->op == OP_AND ? RC_AND2 : RC_OR2;
    /* The same operator on the same leaves, computed on every path. */
    for (i = 0; n == 2 && i < b->shared_count; i++) {
        seen = &b->rp->ops[b->shared[i]];
        if (seen->code == code && b->code[seen->pc].op == ins->op &&
            b->code[seen->pc].result_type == ins->result_type && b->code[seen->pc].index == ins->index &&
            reg_same_leaf(&seen->a, &args[0]) && reg_same_leaf(&seen->b, &args[1]))
            return reg_register(seen->dst);
    }
    op = reg_emit(b, code, pc, 1);
    if (b->failed) return reg_register(0);
    /* The inline operators yield their declared type, as integer_apply does. */
    if (code >= RC_ADD && code <= RC_OR2) b->rtype[b->rp->ops[op].dst] = (unsigned char)ins->result_type;
    b->rp->ops[op].a = args[0];
    if (n == 2) b->rp->ops[op].b = args[1];
    if (n == 2 && !b->level && args[0].mode != RM_REG && args[1].mode != RM_REG &&
        b->shared_count < REG_SHARED) b->shared[b->shared_count++] = op;
    return reg_register(b->rp->ops[op].dst);
}

/* Postfix code[first..last] without CASE or COALESCE. */
static db_reg_operand_t reg_range(db_reg_build_t *b, size_t first, size_t last)
{
    db_reg_operand_t stack[INTEGER_STACK];
    const db_instruction_t *ins;
    size_t i, top, arity;
    top = 0;
    for (i = first; i <= last && !b->failed; i++) {
        ins = b->code + i;
        if (ins->op < OP_NEG) {
            if (top == INTEGER_STACK) { b->failed = 1; break; }
            stack[top++] = reg_leaf(b, i);
            continue;
        }
        arity = ins->op < OP_ADD ? 1 : ins->op < OP_ABS ? 2 : ins->index;
        if (arity < 1 || arity > 2 || top < arity) { b->failed = 1; break; }
        top -= arity;
        stack[top] = reg_operator(b, i, &stack[top], arity);
        top++;
    }
    if (b->failed || top != 1) { b->failed = 1; return reg_register(0); }
    return stack[0];
}

static size_t reg_move(db_reg_build_t *b, size_t dst, db_reg_operand_t from, size_t pc, unsigned char code)
{
    size_t op;
    op = reg_emit(b, code, pc, 0);
    if (b->failed) return 0;
    b->rp->ops[op].dst = dst;
    b->rp->ops[op].a = from;
    return op;
}

static int reg_shared(const db_reg_build_t *b, size_t op)
{
    size_t i;
    for (i = 0; i < b->shared_count; i++) if (b->shared[i] == op) return 1;
    return 0;
}

/* A WHEN condition: its comparison jumps when it is not TRUE. Returns
 * the jump, whose target the caller sets. */
static size_t reg_when(db_reg_build_t *b, db_reg_operand_t value, size_t count, size_t pc)
{
    db_reg_op_t *last;
    size_t jump;
    last = b->rp->count > count ? &b->rp->ops[b->rp->count - 1] : NULL;
    if (last && value.mode == RM_REG && last->dst == value.index && !reg_shared(b, b->rp->count - 1) &&
        ((last->code >= RC_EQ && last->code <= RC_GE) ||
         (last->code == RC_BINARY && b->code[last->pc].op >= OP_EQ && b->code[last->pc].op <= OP_GE))) {
        last->code = (unsigned char)(last->code == RC_BINARY ? RC_CMP_JUMP : RC_JEQ + (last->code - RC_EQ));
        return b->rp->count - 1;
    }
    jump = reg_emit(b, RC_JUMP_FALSE, pc, 0);
    if (!b->failed) b->rp->ops[jump].a = value;
    return jump;
}

/* A CASE whose tests past the first and whose values need no code of
 * their own: every test reads values already computed, so each runs on
 * every row and the result takes the first TRUE one's value without a
 * data-dependent jump. jumps[i] is the i-th test, its value's move
 * follows it, and the ELSE value's move is the last operation. */
static void reg_select_case(db_reg_build_t *b, const size_t *jumps, size_t n, size_t result)
{
    db_reg_op_t *ops, *sel;
    size_t first, i, k;
    unsigned char code;
    ops = b->rp->ops;
    first = jumps[0];
    if (!n || b->rp->count != first + 2 * n + 1) return;
    for (i = 0; i < n; i++) {
        code = ops[jumps[i]].code;
        if (jumps[i] != first + 2 * i || ops[jumps[i] + 1].code != RC_MOVE_JUMP ||
            !((code >= RC_JEQ && code <= RC_JGE) || code == RC_CMP_JUMP || code == RC_JUMP_FALSE ||
              code == RC_JUMP_UNEQUAL)) return;
    }
    if (ops[first + 2 * n].code != RC_MOVE) return;
    memcpy(b->scratch, ops + first, (2 * n + 1) * sizeof(ops[0]));
    /* The ELSE value, then the WHENs from the last: the first TRUE one
     * moves its value last. */
    ops[first] = b->scratch[2 * n];
    for (k = 0; k < n; k++) {
        i = n - 1 - k;
        sel = &ops[first + 1 + k];
        *sel = b->scratch[2 * i];
        code = sel->code;
        sel->code = (unsigned char)(code >= RC_JEQ && code <= RC_JGE ? RC_SEQ + (code - RC_JEQ) :
                                    code == RC_CMP_JUMP ? RC_SCMP : code == RC_JUMP_FALSE ? RC_STRUE : RC_SSAME);
        sel->dst = result;
        sel->target = 0;
        sel->c = b->scratch[2 * i + 1].a;
    }
    b->rp->count = first + 1 + n;
}

/* A COALESCE whose arguments past the first need no code of their own:
 * each later one fills the register while it is NULL. ends[i] is the
 * jump after the i-th argument's move. */
static void reg_select_coalesce(db_reg_build_t *b, const size_t *ends, size_t n, size_t result)
{
    db_reg_op_t *ops, *fill;
    size_t i, first;
    ops = b->rp->ops;
    first = ends[0];
    if (n < 2 || b->rp->count != first + 2 * n - 1) return;
    for (i = 1; i < n; i++)
        if (ends[i] != first + 2 * i || ops[ends[i] - 1].code != RC_MOVE) return;
    for (i = 1; i < n; i++) {
        fill = &ops[first + i - 1];
        *fill = ops[ends[i] - 1];
        fill->c = fill->a;
        fill->code = RC_IFNULL;
        fill->dst = result;
        fill->target = 0;
    }
    b->rp->count = first + n - 1;
}

/* The subtree at pc, as integer_node walks it. */
static db_reg_operand_t reg_node(db_reg_build_t *b, size_t pc, size_t depth)
{
    const db_operand_links_t *links;
    const db_instruction_t *ins;
    db_reg_operand_t args[2], test, value;
    size_t child, arm, result, jump, ends[REG_LIMIT], jumps[REG_LIMIT], n, i, count;
    int typed;
    ends[0] = jumps[0] = 0;
    links = b->p->links;
    if (b->failed || depth > 32) { b->failed = 1; return reg_register(0); }
    if (links[pc].plain) return reg_range(b, links[pc].first, pc);
    ins = b->code + pc;
    child = links[pc].child;
    if (ins->op == OP_CASE || ins->op == OP_SIMPLE_CASE || ins->op == OP_COALESCE) {
        if (b->registers == REG_LIMIT) { b->failed = 1; return reg_register(0); }
        result = b->registers++;
        b->rtype[result] = 0;
        n = 0;
        /* Whether every value the result takes has its type already. */
        typed = 1;
        if (ins->op == OP_COALESCE) {
            for (; child != DB_NONE && !b->failed; child = links[child].sibling) {
                value = reg_node(b, child, depth + 1);
                typed &= reg_typed(b, &value, ins->result_type);
                reg_move(b, result, value, child, RC_MOVE);
                jump = reg_emit(b, RC_JUMP_NOT_NULL, pc, 0);
                if (b->failed) break;
                b->rp->ops[jump].a = reg_register(result);
                ends[n++] = jump;
                /* The other arguments run only when this one is NULL. */
                if (n == 1) b->level++;
            }
        } else {
            test = reg_register(0);
            if (ins->op == OP_SIMPLE_CASE) {
                test = reg_node(b, child, depth + 1);
                child = child == DB_NONE ? DB_NONE : links[child].sibling;
            }
            while (!b->failed && child != DB_NONE && (arm = links[child].sibling) != DB_NONE) {
                count = b->rp->count;
                value = reg_node(b, child, depth + 1);
                if (ins->op == OP_CASE) jump = reg_when(b, value, count, pc);
                else {
                    jump = reg_emit(b, RC_JUMP_UNEQUAL, pc, 0);
                    if (!b->failed) { b->rp->ops[jump].a = test; b->rp->ops[jump].b = value; }
                }
                if (b->failed) break;
                /* Past the first test, code runs on some paths only. */
                if (!n) b->level++;
                value = reg_node(b, arm, depth + 1);
                typed &= reg_typed(b, &value, ins->result_type);
                i = reg_move(b, result, value, arm, RC_MOVE_JUMP);
                if (b->failed) break;
                jumps[n] = jump;
                ends[n++] = i;
                b->rp->ops[jump].target = b->rp->count;
                child = links[arm].sibling;
            }
            if (child == DB_NONE) b->failed = 1;
            else if (!b->failed) {
                if (!n) b->level++;
                value = reg_node(b, child, depth + 1);
                typed &= reg_typed(b, &value, ins->result_type);
                reg_move(b, result, value, child, RC_MOVE);
            }
        }
        if (n) b->level--;
        for (i = 0; i < n && !b->failed; i++) b->rp->ops[ends[i]].target = b->rp->count;
        if (!b->failed && ins->op == OP_COALESCE) reg_select_coalesce(b, ends, n, result);
        else if (!b->failed) reg_select_case(b, jumps, n, result);
        if (!typed) {
            i = reg_emit(b, RC_CHECK, pc, 0);
            if (!b->failed) b->rp->ops[i].a = reg_register(result);
        }
        b->rtype[result] = (unsigned char)ins->result_type;
        return reg_register(result);
    }
    if ((ins->op == OP_AND || ins->op == OP_OR) && ins->index) {
        /* Stopping at a deciding operand: the first into the result, a
         * jump past the second when it decides, then the two combined. */
        if (b->registers == REG_LIMIT || child == DB_NONE || links[child].sibling == DB_NONE) {
            b->failed = 1;
            return reg_register(0);
        }
        /* The first operand's own register when its last operation made it
         * for it alone, else a move into one. */
        count = b->rp->count;
        value = reg_node(b, child, depth + 1);
        if (b->failed) return reg_register(0);
        i = b->rp->count - 1;
        if (value.mode == RM_REG && b->rp->count > count && b->rp->ops[i].dst == value.index && !reg_shared(b, i) &&
            (b->rp->ops[i].code == RC_UNARY || b->rp->ops[i].code == RC_BINARY || b->rp->ops[i].code == RC_LEAF ||
             (b->rp->ops[i].code >= RC_ADD && b->rp->ops[i].code <= RC_OR2)))
            result = value.index;
        else {
            result = b->registers++;
            b->rtype[result] = 0;
            reg_move(b, result, value, child, RC_MOVE);
        }
        jump = reg_emit(b, ins->op == OP_AND ? RC_AND_JUMP : RC_OR_JUMP, pc, 0);
        if (b->failed) return reg_register(0);
        b->rp->ops[jump].a = reg_register(result);
        b->level++;
        args[0] = reg_register(result);
        args[1] = reg_node(b, links[child].sibling, depth + 1);
        if (!b->failed) {
            /* The combination writes the result in place when it is a new
             * operation of its own. */
            count = b->rp->count;
            value = reg_operator(b, pc, args, 2);
            if (!b->failed && value.mode == RM_REG && b->rp->count == count + 1 && b->rp->ops[count].dst == value.index)
                b->rp->ops[count].dst = result;
            else reg_move(b, result, value, pc, RC_MOVE);
        }
        b->level--;
        if (b->failed) return reg_register(0);
        b->rp->ops[jump].target = b->rp->count;
        return reg_register(result);
    }
    for (n = 0; child != DB_NONE && !b->failed; n++, child = links[child].sibling) {
        if (n == 2) { b->failed = 1; break; }
        args[n] = reg_node(b, child, depth + 1);
    }
    if (b->failed) return reg_register(0);
    return reg_operator(b, pc, args, n);
}

/* Compile p once; NULL when it does not fit. The code is built on the
 * stack and kept at its own size. */
static db_reg_program_t *reg_compile(db_stmt_t *s, db_program_t *p)
{
    db_reg_build_t b;
    db_reg_program_t work, *kept;
    db_reg_operand_t result;
    db_error_t saved_error;
    db_status_t saved_kind;
    size_t n, bytes;
    if (p->regs) return p->regs == (void *)p ? NULL : (db_reg_program_t *)p->regs;
    p->regs = p;
    n = ds_vec_size(&p->code);
    if (n < 2) return NULL;
    b.p = p;
    b.code = (const db_instruction_t *)DB_VDATA(&p->code);
    b.rp = &work;
    work.count = 0;
    b.registers = 0;
    b.failed = 0;
    b.level = 0;
    b.shared_count = 0;
    result = p->links ? reg_node(&b, n - 1, 0) : reg_range(&b, 0, n - 1);
    if (!b.failed && result.mode != RM_REG) {
        size_t op;
        if (b.registers == REG_LIMIT) b.failed = 1;
        else {
            op = reg_move(&b, b.registers++, result, n - 1, RC_MOVE);
            if (!b.failed) result = reg_register(work.ops[op].dst);
        }
    }
    if (b.failed) return NULL;
    work.result = result.index;
    bytes = sizeof(work) - (REG_LIMIT - work.count) * sizeof(work.ops[0]);
    saved_error = s->db->error;
    saved_kind = s->db->allocation_error;
    kept = (db_reg_program_t *)db_alloc(s->db, bytes);
    if (!kept) {
        s->db->error = saved_error;
        s->db->allocation_error = saved_kind;
        return NULL;
    }
    memcpy(kept, &work, bytes);
    p->regs = kept;
    return kept;
}

void db_program_uncompile(db_t *db, db_program_t *p)
{
    if (p->regs && p->regs != (void *)p) db_free(db, p->regs);
    p->regs = NULL;
}

/* An operand's value, at its offset from its kind's base. */
#define REG_AT(o) ((const db_value_t *)(base[(o)->mode] + (o)->offset))
/* integer_range's check of a leaf's type against its declared one. */
#define REG_CHECKED(o, x) (!(o)->check || (x)->type == DB_NULL || (int)(x)->type == (int)(o)->want)
#define REG_PUT(op, VAL, TYP) do { \
        db_value_t *r_ = regs + (op)->dst; \
        r_->type = (db_type_t)(TYP); \
        r_->u.basic.integer = (VAL); \
    } while (0)
/* Both operands as INTEGERs in a and b; other values take the general
 * step after the switch. */
#define REG_INTS(op) \
    x = REG_AT(&(op)->a); \
    y = REG_AT(&(op)->b); \
    if (x->type != DB_INTEGER || y->type != DB_INTEGER) break; \
    a = x->u.basic.integer; \
    b = y->u.basic.integer
#define REG_GO(op) (op = rp->ops + (op)->target - 1)

db_status_t db_reg_run(db_stmt_t *s, const db_program_t *p, const void *compiled, const db_value_t *row,
                       db_value_t *out)
{
    const db_reg_program_t *rp;
    db_value_t regs[REG_LIMIT], *d;
    const char *base[4];
    const db_value_t *x, *y, *z;
    long a, b, args[2], m;
    unsigned char types[2];
    int take;
    const db_instruction_t *code;
    const db_reg_op_t *op, *end;
    db_status_t status;
#if LONG_MAX > 2147483647L
    long r;
#endif
    rp = (const db_reg_program_t *)compiled;
    code = (const db_instruction_t *)DB_VDATA(&p->code);
    base[RM_REG] = (const char *)regs;
    base[RM_COLUMN] = (const char *)row;
    base[RM_CONST] = (const char *)code;
    base[RM_PARAM] = (const char *)DB_VDATA(&s->parameters);
    end = rp->ops + rp->count;
    for (op = rp->ops; op < end; op++) {
        switch (op->code) {
        case RC_JEQ: REG_INTS(op); if (a != b) REG_GO(op); continue;
        case RC_JNE: REG_INTS(op); if (a == b) REG_GO(op); continue;
        case RC_JLT: REG_INTS(op); if (a >= b) REG_GO(op); continue;
        case RC_JLE: REG_INTS(op); if (a > b) REG_GO(op); continue;
        case RC_JGT: REG_INTS(op); if (a <= b) REG_GO(op); continue;
        case RC_JGE: REG_INTS(op); if (a < b) REG_GO(op); continue;
        case RC_EQ: REG_INTS(op); REG_PUT(op, a == b, DB_BOOLEAN); continue;
        case RC_NE: REG_INTS(op); REG_PUT(op, a != b, DB_BOOLEAN); continue;
        case RC_LT: REG_INTS(op); REG_PUT(op, a < b, DB_BOOLEAN); continue;
        case RC_LE: REG_INTS(op); REG_PUT(op, a <= b, DB_BOOLEAN); continue;
        case RC_GT: REG_INTS(op); REG_PUT(op, a > b, DB_BOOLEAN); continue;
        case RC_GE: REG_INTS(op); REG_PUT(op, a >= b, DB_BOOLEAN); continue;
#if LONG_MAX > 2147483647L
        /* INTEGERs are 32-bit: a wider long holds any sum or product. */
        case RC_ADD:
            REG_INTS(op);
            r = a + b;
            if (r < DB_INTEGER_MIN || r > DB_INTEGER_MAX) break;
            REG_PUT(op, r, DB_INTEGER);
            continue;
        case RC_SUB:
            REG_INTS(op);
            r = a - b;
            if (r < DB_INTEGER_MIN || r > DB_INTEGER_MAX) break;
            REG_PUT(op, r, DB_INTEGER);
            continue;
        case RC_MUL:
            REG_INTS(op);
            r = a * b;
            if (r < DB_INTEGER_MIN || r > DB_INTEGER_MAX) break;
            REG_PUT(op, r, DB_INTEGER);
            continue;
#endif
        case RC_DIV:
            REG_INTS(op);
            if (!TRUNCATING_DIVISION || b == 0 || (a == DB_INTEGER_MIN && b == -1)) break;
            REG_PUT(op, a / b, DB_INTEGER);
            continue;
        case RC_REM:
            REG_INTS(op);
            if (!TRUNCATING_DIVISION || b == 0 || b == -1) break;
            REG_PUT(op, a % b, DB_INTEGER);
            continue;
#if LONG_MAX > 2147483647L
        case RC_ADD16:
            REG_INTS(op);
            r = a + b;
            if (r < -32768L || r > 32767L) break;
            REG_PUT(op, r, DB_INTEGER);
            continue;
        case RC_SUB16:
            REG_INTS(op);
            r = a - b;
            if (r < -32768L || r > 32767L) break;
            REG_PUT(op, r, DB_INTEGER);
            continue;
        case RC_MUL16:
            REG_INTS(op);
            r = a * b;
            if (r < -32768L || r > 32767L) break;
            REG_PUT(op, r, DB_INTEGER);
            continue;
#endif
        case RC_DIV16:
            REG_INTS(op);
            if (!TRUNCATING_DIVISION || b == 0 || (a == -32768L && b == -1)) break;
            REG_PUT(op, a / b, DB_INTEGER);
            continue;
        case RC_NULLIF:
            x = REG_AT(&op->a);
            y = REG_AT(&op->b);
            if (x->type == DB_INTEGER && y->type == DB_INTEGER) {
                if (x->u.basic.integer == y->u.basic.integer) REG_PUT(op, 0, DB_NULL);
                else REG_PUT(op, x->u.basic.integer, DB_INTEGER);
                continue;
            }
            if (!REG_CHECKED(&op->a, x) || !REG_CHECKED(&op->b, y)) return DB_DONE;
            types[0] = (unsigned char)x->type;
            if (x->type != DB_NULL && y->type != DB_NULL) {
                if (x->type != y->type) return DB_DONE;
                if (x->u.basic.integer == y->u.basic.integer) types[0] = DB_NULL;
            }
            if (types[0] != DB_NULL && types[0] != DB_INTEGER) return DB_DONE;
            REG_PUT(op, x->u.basic.integer, types[0]);
            continue;
        case RC_MOVE:
            x = REG_AT(&op->a);
            if (!REG_CHECKED(&op->a, x)) return DB_DONE;
            REG_PUT(op, x->u.basic.integer, x->type);
            continue;
        case RC_MOVE_JUMP:
            x = REG_AT(&op->a);
            if (!REG_CHECKED(&op->a, x)) return DB_DONE;
            REG_PUT(op, x->u.basic.integer, x->type);
            REG_GO(op);
            continue;
        case RC_JUMP_FALSE:
            x = REG_AT(&op->a);
            if (!REG_CHECKED(&op->a, x)) return DB_DONE;
            if (!(x->type == DB_BOOLEAN && x->u.basic.integer)) REG_GO(op);
            continue;
        case RC_JUMP_UNEQUAL:
            x = REG_AT(&op->a);
            y = REG_AT(&op->b);
            if (!REG_CHECKED(&op->a, x) || !REG_CHECKED(&op->b, y)) return DB_DONE;
            if (x->type != DB_NULL && y->type != DB_NULL && x->type != y->type) return DB_DONE;
            if (!(x->type != DB_NULL && y->type != DB_NULL && x->u.basic.integer == y->u.basic.integer))
                REG_GO(op);
            continue;
        case RC_JUMP_NOT_NULL:
            if (regs[op->a.index].type != DB_NULL) REG_GO(op);
            continue;
        case RC_AND2: case RC_OR2:
            x = REG_AT(&op->a);
            y = REG_AT(&op->b);
            if ((x->type != DB_BOOLEAN && x->type != DB_NULL) || (y->type != DB_BOOLEAN && y->type != DB_NULL) ||
                !REG_CHECKED(&op->a, x) || !REG_CHECKED(&op->b, y)) break;
            take = op->code == RC_OR2;
            if ((x->type == DB_BOOLEAN && (x->u.basic.integer != 0) == take) ||
                (y->type == DB_BOOLEAN && (y->u.basic.integer != 0) == take)) REG_PUT(op, take, DB_BOOLEAN);
            else if (x->type == DB_BOOLEAN && y->type == DB_BOOLEAN) REG_PUT(op, !take, DB_BOOLEAN);
            else REG_PUT(op, 0, DB_NULL);
            continue;
        case RC_AND_JUMP:
            if (regs[op->a.index].type == DB_BOOLEAN && !regs[op->a.index].u.basic.integer) REG_GO(op);
            continue;
        case RC_OR_JUMP:
            if (regs[op->a.index].type == DB_BOOLEAN && regs[op->a.index].u.basic.integer) REG_GO(op);
            continue;
        case RC_JUMP:
            REG_GO(op);
            continue;
        case RC_CHECK:
            x = regs + op->a.index;
            if (x->type != DB_NULL && (int)x->type != code[op->pc].result_type) return DB_DONE;
            continue;
        case RC_LEAF:
            if (!integer_leaf(s, code + op->a.pc, row, &a, &types[0])) return DB_DONE;
            if (types[0] != DB_NULL && types[0] != op->a.want) return DB_DONE;
            REG_PUT(op, a, types[0]);
            continue;
        case RC_SEQ: REG_INTS(op); take = a == b; goto pick;
        case RC_SNE: REG_INTS(op); take = a != b; goto pick;
        case RC_SLT: REG_INTS(op); take = a < b; goto pick;
        case RC_SLE: REG_INTS(op); take = a <= b; goto pick;
        case RC_SGT: REG_INTS(op); take = a > b; goto pick;
        case RC_SGE: REG_INTS(op); take = a >= b; goto pick;
        case RC_STRUE:
            x = REG_AT(&op->a);
            if (!REG_CHECKED(&op->a, x)) return DB_DONE;
            take = x->type == DB_BOOLEAN && x->u.basic.integer;
            goto pick;
        case RC_SSAME:
            x = REG_AT(&op->a);
            y = REG_AT(&op->b);
            if (!REG_CHECKED(&op->a, x) || !REG_CHECKED(&op->b, y)) return DB_DONE;
            if (x->type != DB_NULL && y->type != DB_NULL && x->type != y->type) return DB_DONE;
            take = x->type != DB_NULL && y->type != DB_NULL && x->u.basic.integer == y->u.basic.integer;
            goto pick;
        case RC_IFNULL:
            take = regs[op->dst].type == DB_NULL;
            goto pick;
        default: /* RC_UNARY, RC_BINARY, RC_CMP_JUMP, RC_SCMP */
            break;
        }
        /* The general step: integer_apply on operands integer_range has
         * checked; a comparison deciding a WHEN jumps unless TRUE. */
        x = REG_AT(&op->a);
        if (!REG_CHECKED(&op->a, x)) return DB_DONE;
        args[0] = x->u.basic.integer;
        types[0] = (unsigned char)x->type;
        if (op->code != RC_UNARY) {
            y = REG_AT(&op->b);
            if (!REG_CHECKED(&op->b, y)) return DB_DONE;
            args[1] = y->u.basic.integer;
            types[1] = (unsigned char)y->type;
        }
        status = DB_OK;
        if (!integer_apply(s, code + op->pc, args, types, &status)) return DB_DONE;
        if (status != DB_OK) return status;
        if (op->code < RC_SEQ) {
            if (op->code == RC_CMP_JUMP || op->code >= RC_JEQ) {
                if (!(types[0] == DB_BOOLEAN && args[0])) REG_GO(op);
            } else REG_PUT(op, args[0], types[0]);
            continue;
        }
        take = types[0] == DB_BOOLEAN && args[0];
    pick:
        /* The register takes c's value when take is 1, without a jump. */
        z = REG_AT(&op->c);
        if (!REG_CHECKED(&op->c, z)) return DB_DONE;
        d = regs + op->dst;
        m = -(long)take;
        d->u.basic.integer = (z->u.basic.integer & m) | (d->u.basic.integer & ~m);
        d->type = (db_type_t)(((int)z->type & (int)m) | ((int)d->type & ~(int)m));
    }
    x = regs + rp->result;
    db_value_clear(out);
    if (x->type != DB_NULL) {
        out->type = x->type;
        out->u.basic.integer = x->u.basic.integer;
    }
    return DB_OK;
}

static int eval_integer(db_stmt_t *s, const db_program_t *p, const db_value_t *row,
                        db_value_t *out, db_status_t *status)
{
    long v;
    unsigned char t;
    size_t n;
    int done;
    const db_reg_program_t *rp;
    *status = DB_OK;
    n = ds_vec_size(&p->code);
    rp = p->regs == (void *)p ? NULL : p->regs ? (const db_reg_program_t *)p->regs :
         reg_compile(s, (db_program_t *)p);
    if (rp) {
        *status = db_reg_run(s, p, rp, row, out);
        if (*status == DB_DONE) {
            *status = DB_OK;
            return 0;
        }
        return 1;
    }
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

/* One INTEGER operation on two leaves, the usual computed key or
 * expression, as db_reg_run computes it but without its frame: 1 when
 * done, 0 to run the program (a NULL, another type, an error to raise). */
static int reg_single(db_stmt_t *s, const db_reg_op_t *op, const db_value_t *row, db_value_t *out)
{
    const db_reg_operand_t *o;
    const db_value_t *x;
    long v[2], r;
    int k;
    for (k = 0; k < 2; k++) {
        o = k ? &op->b : &op->a;
        if (o->mode == RM_CONST) {
            if (o->type != DB_INTEGER) return 0;
            v[k] = o->value;
            continue;
        }
        if (o->mode == RM_COLUMN) x = row + o->index;
        else if (o->mode == RM_PARAM) x = &((const db_parameter_t *)DB_VDATA(&s->parameters))[o->index].value;
        else return 0;
        if (x->type != DB_INTEGER || o->want != DB_INTEGER) return 0;
        v[k] = x->u.basic.integer;
    }
    switch (op->code) {
#if LONG_MAX > 2147483647L
    case RC_ADD: r = v[0] + v[1]; break;
    case RC_SUB: r = v[0] - v[1]; break;
    case RC_MUL: r = v[0] * v[1]; break;
#endif
    case RC_DIV:
        if (!TRUNCATING_DIVISION || !v[1] || (v[0] == DB_INTEGER_MIN && v[1] == -1)) return 0;
        r = v[0] / v[1];
        break;
    case RC_REM:
        if (!TRUNCATING_DIVISION || !v[1] || v[1] == -1) return 0;
        r = v[0] % v[1];
        break;
    default: return 0;
    }
    if (r < DB_INTEGER_MIN || r > DB_INTEGER_MAX) return 0;
    db_value_clear(out);
    out->type = DB_INTEGER;
    out->u.basic.integer = r;
    return 1;
}

/* A lone column or other leaf, the most common program, without the
 * general interpreter's frame. */
int db_program_collation(const db_program_t *program)
{
    const db_instruction_t *last;
    if (!program || !DB_VSIZE(&program->code)) return 0;
    last = (const db_instruction_t *)DB_VDATA(&program->code) + DB_VSIZE(&program->code) - 1;
    return last->op == OP_COLLATE ? (int)(last->value.u.basic.integer & 0x7F) : 0;
}

/* A program of more than one instruction: compiled INTEGER code as
 * eval_integer runs it, else the interpreter. Apart from db_eval, whose
 * lone leaves then need no frame of this size. */
db_status_t db_eval_compound(db_stmt_t *stmt, const db_program_t *program,
                             const db_value_t *row, db_value_t *out)
{
    if (program->regs && program->regs != (const void *)program) {
        const db_reg_program_t *rp;
        db_status_t status;
        rp = (const db_reg_program_t *)program->regs;
        if (rp->count == 1 && rp->ops[0].code >= RC_ADD && rp->ops[0].code <= RC_REM &&
            reg_single(stmt, rp->ops, row, out)) return DB_OK;
        status = db_reg_run(stmt, program, rp, row, out);
        if (status != DB_DONE) return status;
    }
    return db_eval_program(stmt, program, row, out);
}

db_status_t db_eval(db_stmt_t *stmt, const db_program_t *program,
                     const db_value_t *row, db_value_t *out)
{
    const db_instruction_t *ins;
    const db_value_t *x;
    if (DB_VSIZE(&program->code) != 1) return db_eval_compound(stmt, program, row, out);
    ins = (const db_instruction_t *)DB_VDATA(&program->code);
    switch (ins->op) {
    case OP_COLUMN: case OP_SET_FIELD: case OP_GROUP: case OP_WINDOW: case OP_SLOT: case OP_OUTPUT:
        x = row + ins->index;
        break;
    case OP_AGG:
        x = stmt->aggregate_values + ins->index;
        break;
    case OP_PARAM:
        x = &((const db_parameter_t *)DB_VDATA(&stmt->parameters))[ins->index].value;
        break;
    case OP_LITERAL:
        x = &ins->value;
        break;
    default:
        return db_eval_program(stmt, program, row, out);
    }
    *out = *x;
    if ((int)out->type != ins->result_type && out->type != DB_NULL)
        return db_widen_zoned(stmt->db, out, ins->result_type, ins->offset);
    return DB_OK;
}

db_status_t db_eval_program(db_stmt_t *stmt, const db_program_t *program,
                            const db_value_t *row, db_value_t *out)
{
    size_t i, n;
    size_t top;
    db_instruction_t *ins, *code;
    db_value_t a;
    db_value_t b;
    db_value_t result;
    db_status_t status;
    if (DB_VSIZE(&program->code) == 1) {
        ins = (db_instruction_t *)DB_VDATA(&program->code);
        if (ins->op < OP_NEG) {
            *out = leaf(stmt, ins, row);
            if ((int)out->type != ins->result_type && out->type != DB_NULL)
                return db_widen_zoned(stmt->db, out, ins->result_type, ins->offset);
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
    code = (db_instruction_t *)DB_VDATA(&program->code);
    n = DB_VSIZE(&program->code);
    (void)a;
    (void)b;
    for (i = 0; i < n; i++) {
        db_value_t *slot;
        ins = code + i;
        /* Leaves land on the stack directly; operators read their
         * operands there and return through a separate value. */
        if (ins->op == OP_COLUMN) stmt->stack[top] = row[ins->index];
        else if (ins->op == OP_LITERAL) stmt->stack[top] = ins->value;
        else if (ins->op < OP_NEG) stmt->stack[top] = leaf(stmt, ins, row);
        else {
            if (ins->op >= OP_ABS) {
                top -= ins->index;
                status = db_scalar(stmt, ins, &stmt->stack[top], &result);
            } else if (ins->op >= OP_ADD) {
                top -= 2;
                status = db_apply(stmt->db, ins->op, &stmt->stack[top], &stmt->stack[top + 1], ins->offset, &result);
            } else {
                top -= 1;
                status = db_apply(stmt->db, ins->op, &stmt->stack[top], &stmt->stack[top], ins->offset, &result);
            }
            if (status == DB_OK && ins->value.zone == DB_SMALL_RESULT) status = small_result(stmt->db, ins, &result);
            if (status != DB_OK) return status;
            if (result.type == DB_TEXT)
                result.zone = result_collation(ins, &stmt->stack[top],
                                               ins->op >= OP_ABS ? ins->index : ins->op >= OP_ADD ? 2 : 1,
                                               result.zone);
            stmt->stack[top] = result;
        }
        /* Most results already have their type: widen only the others. */
        slot = &stmt->stack[top++];
        if ((int)slot->type != ins->result_type && slot->type != DB_NULL) {
            status = db_widen_zoned(stmt->db, slot, ins->result_type, ins->offset);
            if (status != DB_OK) return status;
        }
    }
    *out = stmt->stack[0];
    return DB_OK;
}
