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
    if (op == OP_SUBSTRING) {
        for (i = 0; i < ins->index; i++) {
            type = i ? DB_INTEGER : DB_TEXT;
            if (!unify(&type, (int)args[i].integer)) goto mismatch;
        }
        *out = DB_TEXT;
        return DB_OK;
    }
    for (i = 0; i < ins->index; i++) {
        actual = (int)args[i].integer;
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
        *out = DB_INTEGER;
    } else if (op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM ||
               op == OP_OCTETS || op == OP_CHARS || op == OP_LIKE || op == OP_POSITION) {
        if (!unify(&type, DB_TEXT)) goto mismatch;
        *out = (op == OP_OCTETS || op == OP_CHARS || op == OP_POSITION) ? DB_INTEGER : op == OP_LIKE ? DB_BOOLEAN : DB_TEXT;
    } else if (op == OP_IN || op == OP_BETWEEN) *out = DB_BOOLEAN;
    else if (op == OP_NULLIF) *out = (int)args[0].integer;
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
    value = args[0].text;
    pattern = args[1].text;
    esc = -1;
    if (ins->index == 3) {
        if (args[2].text.size != 1)
            return db_fail(db, DB_RANGE, ins->offset, "LIKE ESCAPE requires one byte");
        esc = (unsigned char)args[2].text.data[0];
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
    out->integer = p == pattern.size;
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
    text = &args[0].text;
    if (!db_utf8_length(text, &chars))
        return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for SUBSTRING");
    first = args[1].integer;
    start = first > 1 ? skip_chars(text, 0, (unsigned long)(first - 1)) : 0;
    end = text->size;
    if (ins->index == 3) {
        if (args[2].integer < 0)
            return db_fail(db, DB_RANGE, ins->offset, "negative SUBSTRING length");
        count = (unsigned long)args[2].integer;
        if (first < 1) {
            missing = 1UL - (unsigned long)first;
            count = count > missing ? count - missing : 0;
        }
        end = skip_chars(text, start, count);
    }
    out->type = DB_TEXT;
    out->text.data = start ? text->data + start : text->data;
    out->text.size = end - start;
    return DB_OK;
}

static db_status_t text_position(db_t *db, const db_instruction_t *ins,
                                 const db_value_t *args, db_value_t *out)
{
    db_text_t haystack;
    const db_text_t *needle;
    size_t chars;
    long at;
    needle = &args[0].text;
    haystack = args[1].text;
    if (!db_utf8_length(needle, &chars) || !db_utf8_length(&haystack, &chars))
        return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for POSITION");
    out->type = DB_INTEGER;
    if (!needle->size) { out->integer = 1; return DB_OK; }
    if (haystack.size > (unsigned long)LONG_MAX)
        return db_fail(db, DB_LIMIT, ins->offset, "POSITION input exceeds host search limit");
    at = ds_mem_find(haystack.data, haystack.size, needle->data, needle->size, 0);
    if (at >= 0) {
        haystack.size = (size_t)at;
        db_utf8_length(&haystack, &chars);
        if (chars >= (unsigned long)DB_INTEGER_MAX)
            return db_fail(db, DB_RANGE, ins->offset, "POSITION exceeds INTEGER range");
        out->integer = (long)chars + 1;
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
    if (op == OP_IN) {
        unknown = 0;
        for (i = 1; i < ins->index; i++) {
            if (args[0].type == DB_NULL || args[i].type == DB_NULL) unknown = 1;
            else if (!db_compare_values(args, &args[i])) {
                out->type = DB_BOOLEAN; out->integer = 1; return DB_OK;
            }
        }
        if (!unknown) out->type = DB_BOOLEAN;
        return DB_OK;
    }
    if (op == OP_BETWEEN) {
        db_apply(db, OP_GE, args, args+1, ins->offset, &lower);
        db_apply(db, OP_LE, args, args+2, ins->offset, &upper);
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
    if (op == OP_SUBSTRING) return substring(db, ins, args, out);
    if (op == OP_POSITION) return text_position(db, ins, args, out);
    if (op == OP_LIKE) return like(db, ins, args, out);
    if (op == OP_MOD) return db_apply(db, OP_REM, args, args+1, ins->offset, out);
    if (op == OP_ABS && args[0].integer < 0)
        return db_apply(db, OP_NEG, args, args, ins->offset, out);
    *out = args[0];
    if (op == OP_SIGN) out->integer = (out->integer > 0) - (out->integer < 0);
    if (op == OP_OCTETS || op == OP_CHARS) {
        size_t length;
        length = out->text.size;
        if (op == OP_CHARS && !db_utf8_length(&out->text, &length))
            return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for character length");
        if (length > (unsigned long)DB_INTEGER_MAX)
            return db_fail(db, DB_RANGE, ins->offset, "text length exceeds INTEGER range");
        out->type = DB_INTEGER;
        out->integer = (long)length;
    }
    if (op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM) {
        start = 0; end = out->text.size;
        if (op != OP_RTRIM)
            while (start < end && out->text.data[start] == ' ') start++;
        if (op != OP_LTRIM)
            while (start < end && out->text.data[end-1] == ' ') end--;
        if (start) out->text.data += start;
        out->text.size = end-start;
        out->integer = 0; /* TRIM produces variable-width text. */
    }
    return DB_OK;
}
