#include "internal.h"
#include <dsa/algorithms/str_algo.h>

/* Count Unicode scalar values. Reject overlong encodings, surrogates,
 * truncated sequences and values beyond U+10FFFF. Embedded NUL is data. */
int db_utf8_length(const db_text_t *text, size_t *count)
{
    const unsigned char *p;
    size_t i, n, length;
    unsigned int lead, k, continuation;
    p = (const unsigned char *)text->data;
    i = length = 0;
    n = text->size;
    while (i < n) {
        lead = p[i++];
        if (lead < 128) k = 0;
        else if (lead >= 194 && lead <= 223) k = 1;
        else if (lead >= 224 && lead <= 239) k = 2;
        else if (lead >= 240 && lead <= 244) k = 3;
        else return 0;
        if (k > n-i) return 0;
        if (k && ((lead == 224 && p[i] < 160) || (lead == 237 && p[i] >= 160) ||
                  (lead == 240 && p[i] < 144) || (lead == 244 && p[i] >= 144))) return 0;
        while (k) {
            continuation = p[i++];
            if ((continuation & 192U) != 128U) return 0;
            k--;
        }
        length++;
    }
    *count = length;
    return 1;
}

/* UNKNOWN denotes a parameter before binding. NULL unifies with any type. */
static int unify(int *type, int other)
{
    if (other == DB_NULL) return 1;
    if (*type == DB_NULL || *type == DB_UNKNOWN) { *type = other; return 1; }
    if (db_can_assign_type(*type,other) || db_can_assign_type(other,*type)) {
        if (other > *type) *type = other;
        return 1;
    }
    return other == DB_UNKNOWN || *type == other;
}

db_status_t db_scalar_type(db_stmt_t *s, const db_instruction_t *ins,
                           const db_value_t *args, int *out)
{
    db_op_t op;
    size_t i, first;
    int type, test, actual;
    op = ins->op;
    type = test = DB_NULL;
    first = op == OP_SIMPLE_CASE ? 1 : 0;
    if (op >= OP_BITAND && op <= OP_BIT_COUNT) {
        type = DB_INTEGER;
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual == DB_BIGINT) type = DB_BIGINT;
            else if (actual != DB_INTEGER && actual != DB_NULL && actual != DB_UNKNOWN)
                goto mismatch;
        }
        *out = op == OP_BIT_COUNT ? DB_INTEGER : type;
        return DB_OK;
    }
    if (op == OP_TIMESTAMPADD || op == OP_TIMESTAMPDIFF) {
        for (i=0; i<2; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual == DB_NULL || actual == DB_UNKNOWN) continue;
            if (op == OP_TIMESTAMPADD && i == 0) {
                if (actual != DB_INTEGER) goto mismatch;
            } else if (actual != DB_DATE && actual != DB_TIMESTAMP) goto mismatch;
        }
        *out = op == OP_TIMESTAMPDIFF ? DB_BIGINT :
               ins->value.u.basic.integer > UNIT_DAY ? DB_TIMESTAMP : (int)args[1].u.basic.integer;
        return DB_OK;
    }
    if (op >= OP_YEAR && op <= OP_MICROSECOND) {
        actual = (int)args[0].u.basic.integer;
        if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_TIMESTAMP &&
            actual != (op <= OP_ISOYEAR ? DB_DATE : DB_TIME)) goto mismatch;
        *out = op == OP_SECOND ? DB_DECIMAL : DB_INTEGER;
        return DB_OK;
    }
    if (op == OP_MAKE_DATE || op == OP_MAKE_TIME || op == OP_MAKE_TIMESTAMP || op == OP_DATE_TRUNC) {
        for (i=0; i<ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual == DB_NULL || actual == DB_UNKNOWN) continue;
            if (op == OP_DATE_TRUNC && i == 1) {
                if (!db_is_temporal(actual)) goto mismatch;
            } else {
                type = op == OP_MAKE_TIMESTAMP ? (i ? DB_TIME : DB_DATE) :
                       op == OP_DATE_TRUNC ? DB_TEXT : DB_INTEGER;
                if (actual != type) goto mismatch;
            }
        }
        *out = op == OP_DATE_TRUNC ? (int)args[1].u.basic.integer :
               op == OP_MAKE_DATE ? DB_DATE : op == OP_MAKE_TIME ? DB_TIME : DB_TIMESTAMP;
        return DB_OK;
    }
    if (op == OP_ROUND || op == OP_TRUNC || op == OP_FLOOR || op == OP_CEIL) {
        type = (int)args[0].u.basic.integer;
        if (!db_is_numeric(type) && type != DB_UNKNOWN && type != DB_NULL) goto mismatch;
        if (ins->index == 2) {
            actual = (int)args[1].u.basic.integer;
            if (actual != DB_INTEGER && actual != DB_UNKNOWN && actual != DB_NULL) goto mismatch;
        }
        *out = type;
        return DB_OK;
    }
    if (op == OP_CAST) {
        actual = (int)args[0].u.basic.integer;
        if (db_is_temporal(ins->value.type)) {
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_TEXT &&
                actual != (int)ins->value.type && actual != DB_TIMESTAMP &&
                !(actual == DB_DATE && ins->value.type == DB_TIMESTAMP)) goto mismatch;
        } else if (!db_is_numeric(actual) && actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_TEXT)
            goto mismatch;
        *out = ins->value.type;
        return DB_OK;
    }
    if (op == OP_SUBSTRING || op == OP_LEFT || op == OP_RIGHT) {
        for (i = 0; i < ins->index; i++) {
            type = i ? DB_INTEGER : DB_TEXT;
            actual = (int)args[i].u.basic.integer;
            if (actual != type && actual != DB_UNKNOWN && actual != DB_NULL) goto mismatch;
        }
        *out = DB_TEXT;
        return DB_OK;
    }
    for (i = 0; i < ins->index; i++) {
        actual = (int)args[i].u.basic.integer;
        if (op == OP_CASE || op == OP_SIMPLE_CASE) {
            if (i < first || (i != ins->index - 1 && (i - first) % 2 == 0)) {
                if (op == OP_CASE) test = DB_BOOLEAN;
                if (!unify(&test, actual)) goto mismatch;
                continue;
            }
        }
        if (!unify(&type, actual)) goto mismatch;
    }
    if (op == OP_ABS || op == OP_SIGN || op == OP_MOD) {
        if (!unify(&type, DB_INTEGER)) goto mismatch;
        *out = op == OP_SIGN ? DB_INTEGER : type;
    } else if (op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM ||
               op == OP_OCTETS || op == OP_CHARS || op == OP_LIKE || op == OP_POSITION ||
               op == OP_STARTS_WITH || op == OP_ENDS_WITH || op == OP_BITS) {
        if (!unify(&type, DB_TEXT)) goto mismatch;
        if (op == OP_LIKE || op == OP_STARTS_WITH || op == OP_ENDS_WITH) *out = DB_BOOLEAN;
        else if (op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM) *out = DB_TEXT;
        else *out = DB_INTEGER;
    } else if (op == OP_ANY_VALUES || op == OP_ALL_VALUES || op == OP_IN || op == OP_BETWEEN || op == OP_BETWEEN_SYMMETRIC) *out = DB_BOOLEAN;
    else if (op == OP_NULLIF) *out = (int)args[0].u.basic.integer;
    else *out = type;
    return DB_OK;
mismatch:
    return db_fail(s->db, DB_TYPE, ins->offset, "incompatible scalar expression types");
}

/* SQL TEXT is a counted byte string. Backtrack only to the most recent
 * percent wildcard. A separate pattern pass validates escapes even when
 * a literal mismatch would otherwise end the search early. */
static db_status_t like(db_t *db, const db_instruction_t *ins,
                        const db_value_t *args, db_value_t *out)
{
    db_text_t value, pattern;
    size_t v, p, retry, star;
    int escaped, esc, ch;
    value = args[0].u.basic.text;
    pattern = args[1].u.basic.text;
    esc = -1;
    if (ins->index == 3) {
        if (args[2].u.basic.text.size != 1)
            return db_fail(db, DB_RANGE, ins->offset, "LIKE ESCAPE requires one byte");
        esc = (unsigned char)args[2].u.basic.text.data[0];
        for (p = 0; p < pattern.size; p++)
            if ((unsigned char)pattern.data[p] == esc && ++p == pattern.size)
                return db_fail(db, DB_RANGE, ins->offset, "incomplete LIKE escape");
    }
    p = v = retry = 0;
    star = DB_NONE;
    out->type = DB_BOOLEAN;
    while (v < value.size) {
        if (p < pattern.size) {
            ch = (unsigned char)pattern.data[p++];
            escaped = ch == esc;
            if (escaped) ch = (unsigned char)pattern.data[p++];
            if (!escaped && ch == '%') { star = p; retry = v; continue; }
            if ((!escaped && ch == '_') || ch == (unsigned char)value.data[v]) {
                v++;
                continue;
            }
        }
        if (star == DB_NONE) return DB_OK;
        p = star;
        v = ++retry;
    }
    while (p < pattern.size && pattern.data[p] == '%' && esc != '%') p++;
    out->u.basic.integer = p == pattern.size;
    return DB_OK;
}

/* Byte offset after up to count scalar values in a validated UTF-8 string. */
static size_t skip_chars(const db_text_t *text, size_t offset, unsigned long count)
{
    while (count && offset < text->size) {
        offset++;
        while (offset < text->size && ((unsigned char)text->data[offset] & 192U) == 128U)
            offset++;
        count--;
    }
    return offset;
}

static db_status_t substring(db_t *db, const db_instruction_t *ins,
                             const db_value_t *args, db_value_t *out)
{
    const db_text_t *text;
    size_t start, end, chars;
    long first;
    unsigned long count, missing;
    text = &args[0].u.basic.text;
    if (!db_utf8_length(text, &chars))
        return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for SUBSTRING");
    first = args[1].u.basic.integer;
    start = first > 1 ? skip_chars(text, 0, (unsigned long)(first - 1)) : 0;
    end = text->size;
    if (ins->index == 3) {
        if (args[2].u.basic.integer < 0)
            return db_fail(db, DB_RANGE, ins->offset, "negative SUBSTRING length");
        count = (unsigned long)args[2].u.basic.integer;
        if (first < 1) {
            missing = 1UL - (unsigned long)first;
            count = count > missing ? count - missing : 0;
        }
        end = skip_chars(text, start, count);
    }
    out->type = DB_TEXT;
    out->u.basic.text.data = start ? text->data + start : text->data;
    out->u.basic.text.size = end - start;
    return DB_OK;
}

static db_status_t text_edge(db_t *db, const db_instruction_t *ins,
                             const db_value_t *args, db_value_t *out)
{
    size_t chars, keep, boundary;
    unsigned long requested;
    long count;
    const db_text_t *text;
    text = &args[0].u.basic.text;
    if (!db_utf8_length(text, &chars))
        return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for LEFT or RIGHT");
    count = args[1].u.basic.integer;
    requested = count < 0 ? 0UL - (unsigned long)count : (unsigned long)count;
    keep = requested < chars ? (size_t)requested : chars;
    if (count < 0) keep = chars - keep;
    boundary = skip_chars(text, 0, ins->op == OP_LEFT ? keep : chars - keep);
    out->type = DB_TEXT;
    out->u.basic.text = *text;
    if (ins->op == OP_LEFT) out->u.basic.text.size = boundary;
    else {
        if (boundary) out->u.basic.text.data += boundary;
        out->u.basic.text.size -= boundary;
    }
    return DB_OK;
}

static db_status_t text_position(db_t *db, const db_instruction_t *ins,
                                 const db_value_t *args, db_value_t *out)
{
    db_text_t haystack;
    const db_text_t *needle;
    size_t chars;
    long at;
    needle = &args[0].u.basic.text;
    haystack = args[1].u.basic.text;
    if (!db_utf8_length(needle, &chars) || !db_utf8_length(&haystack, &chars))
        return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for POSITION");
    out->type = DB_INTEGER;
    if (!needle->size) { out->u.basic.integer = 1; return DB_OK; }
    if (haystack.size > (unsigned long)LONG_MAX)
        return db_fail(db, DB_LIMIT, ins->offset, "POSITION input exceeds host search limit");
    at = ds_mem_find(haystack.data, haystack.size, needle->data, needle->size, 0);
    if (at >= 0) {
        haystack.size = (size_t)at;
        db_utf8_length(&haystack, &chars);
        if (chars >= (unsigned long)DB_INTEGER_MAX)
            return db_fail(db, DB_RANGE, ins->offset, "POSITION exceeds INTEGER range");
        out->u.basic.integer = (long)chars + 1;
    }
    return DB_OK;
}

db_status_t db_scalar(db_t *db, const db_instruction_t *ins,
                      const db_value_t *args, db_value_t *out)
{
    db_op_t op;
    size_t i, start, end;
    int unknown, cmp;
    db_value_t lower, upper;
    op = ins->op;
    db_value_clear(out);
    if (op == OP_ANY_VALUES || op == OP_ALL_VALUES) {
        int wanted;
        wanted = op == OP_ANY_VALUES;
        unknown = 0;
        for (i=1; i<ins->index; i++) {
            db_apply(db,(db_op_t)ins->value.u.basic.integer,args,args+i,ins->offset,&lower);
            if (lower.type == DB_NULL) unknown = 1;
            else if (lower.u.basic.integer == wanted) { *out = lower; return DB_OK; }
        }
        if (!unknown) { out->type = DB_BOOLEAN; out->u.basic.integer = !wanted; }
        return DB_OK;
    }
    if (op == OP_IN) {
        unknown = 0;
        for (i = 1; i < ins->index; i++) {
            if (args[0].type == DB_NULL || args[i].type == DB_NULL) unknown = 1;
            else if (!db_compare_values(args, &args[i])) {
                out->type = DB_BOOLEAN; out->u.basic.integer = 1; return DB_OK;
            }
        }
        if (!unknown) out->type = DB_BOOLEAN;
        return DB_OK;
    }
    if (op == OP_BETWEEN || op == OP_BETWEEN_SYMMETRIC) {
        const db_value_t *lo, *hi;
        lo = args+1;
        hi = args+2;
        if (op == OP_BETWEEN_SYMMETRIC) {
            if (lo->type == DB_NULL || hi->type == DB_NULL) return DB_OK;
            if (db_compare_values(lo,hi) > 0) { lo = args+2; hi = args+1; }
        }
        db_apply(db, OP_GE, args, lo, ins->offset, &lower);
        db_apply(db, OP_LE, args, hi, ins->offset, &upper);
        return db_apply(db, OP_AND, &lower, &upper, ins->offset, out);
    }
    if (op == OP_NULLIF) {
        if (args[1].type == DB_NULL || db_compare_values(args, args+1))
            *out = args[0];
        return DB_OK;
    }
    /* GREATEST/LEAST ignore NULL inputs. */
    if (op == OP_GREATEST || op == OP_LEAST) {
        for (i = 0; i < ins->index; i++) {
            if (args[i].type == DB_NULL) continue;
            cmp = db_compare_values(&args[i], out);
            if (out->type == DB_NULL || (op == OP_LEAST ? cmp < 0 : cmp > 0)) *out = args[i];
        }
        return DB_OK;
    }
    for (i = 0; i < ins->index; i++) if (args[i].type == DB_NULL) return DB_OK;
    if (op >= OP_BITAND && op <= OP_BIT_COUNT) {
        db_bitwise(op, args, &args[ins->index-1], out);
        return DB_OK;
    }
    if (op >= OP_YEAR) return db_temporal_function(db,ins,args,out);
    if (op == OP_CAST && db_is_temporal(ins->value.type)) {
        if (args->type == DB_TEXT) {
            db_status_t status;
            status = db_parse_temporal(db,args->u.basic.text.data,args->u.basic.text.size,
                                       ins->value.type,ins->offset,out);
            if (status != DB_OK) return status;
        } else *out = db_temporal_part(ins->value.type,args->u.temporal);
        return db_temporal_precision(db,out,ins->value.u.cast.precision,ins->offset);
    }
    if (op == OP_CAST) {
        db_column_t target;
        db_value_t parsed;
        db_status_t status;
        memset(&target,0,sizeof(target));
        target.type = ins->value.type;
        target.precision = ins->value.u.cast.precision;
        target.scale = ins->value.u.cast.scale;
        target.smallint = ins->value.u.cast.smallint;
        if (args->type == DB_TEXT) {
            status = db_parse_number(db,args->u.basic.text.data,args->u.basic.text.size,0,
                                     DB_DECIMAL,ins->offset,&parsed);
            if (status != DB_OK) return status;
            args = &parsed;
        }
        return db_numeric_assign(db,&target,args,out);
    }
    if (op == OP_ROUND || op == OP_TRUNC || op == OP_FLOOR || op == OP_CEIL)
        return db_round_number(db, op, args, ins->index == 2 ? args[1].u.basic.integer : 0,
                               ins->offset, out);
    if (op == OP_SUBSTRING) return substring(db, ins, args, out);
    if (op == OP_LEFT || op == OP_RIGHT) return text_edge(db, ins, args, out);
    if (op == OP_STARTS_WITH || op == OP_ENDS_WITH) {
        size_t bytes, match;
        const char *data;
        bytes = args[0].u.basic.text.size;
        match = args[1].u.basic.text.size;
        out->type = DB_BOOLEAN;
        if (match <= bytes) {
            data = args[0].u.basic.text.data;
            if (match && op == OP_ENDS_WITH) data += bytes-match;
            out->u.basic.integer = !match || !memcmp(data, args[1].u.basic.text.data, match);
        }
        return DB_OK;
    }
    if (op == OP_POSITION) return text_position(db, ins, args, out);
    if (op == OP_LIKE) return like(db, ins, args, out);
    if (op == OP_MOD) return db_apply(db, OP_REM, args, args+1, ins->offset, out);
    if (op == OP_SIGN && db_is_wide(args[0].type)) {
        db_value_t zero;
        db_value_clear(&zero); zero.type = DB_INTEGER;
        out->type = DB_INTEGER;
        out->u.basic.integer = db_numeric_compare(args,&zero);
        return DB_OK;
    }
    if (op == OP_ABS && (db_is_wide(args[0].type) ? args[0].u.num.negative : args[0].u.basic.integer < 0))
        return db_apply(db, OP_NEG, args, args, ins->offset, out);
    *out = args[0];
    if (op == OP_SIGN) out->u.basic.integer = (out->u.basic.integer > 0) - (out->u.basic.integer < 0);
    if (op == OP_OCTETS || op == OP_CHARS || op == OP_BITS) {
        size_t length;
        length = out->u.basic.text.size;
        if (op == OP_CHARS && !db_utf8_length(&out->u.basic.text, &length))
            return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for character length");
        if (length > (unsigned long)DB_INTEGER_MAX / (op == OP_BITS ? 8UL : 1UL))
            return db_fail(db, DB_RANGE, ins->offset, "text length exceeds INTEGER range");
        out->type = DB_INTEGER;
        out->u.basic.integer = (long)length * (op == OP_BITS ? 8 : 1);
    }
    if (op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM) {
        const char *trim;
        size_t width, chars;
        trim = " "; width = 1;
        if (ins->index == 2) {
            if (!db_utf8_length(&args[1].u.basic.text, &chars) || chars != 1)
                return db_fail(db, DB_RANGE, ins->offset, "TRIM requires one UTF-8 character");
            trim = args[1].u.basic.text.data;
            width = args[1].u.basic.text.size;
        }
        start = 0; end = out->u.basic.text.size;
        if (op != OP_RTRIM)
            while (end-start >= width && !memcmp(out->u.basic.text.data+start, trim, width)) start += width;
        if (op != OP_LTRIM)
            while (end-start >= width && !memcmp(out->u.basic.text.data+end-width, trim, width)) end -= width;
        if (start) out->u.basic.text.data += start;
        out->u.basic.text.size = end-start;
        out->u.basic.integer = 0; /* TRIM produces variable-width text. */
    }
    return DB_OK;
}
