/* PostgreSQL's built-in functions that are none of the SQL standard's and
 * that applications call, beside contrib.c's (OP_CONTRIB codes from
 * BUILTIN_FIRST): to_regclass and its kin, clock_timestamp and
 * timeofday, convert_from and convert_to (UTF8, LATIN1, WIN1252,
 * SQL_ASCII), get_byte, set_byte, get_bit and set_bit, uuidv7,
 * uuid_extract_version and uuid_extract_timestamp, a cast to uuid (its
 * input checked, written as PostgreSQL writes it), uuid_send, int2send,
 * int4send and int8send, unistr, to_bin and to_oct, pg_size_bytes and
 * crc32c. Each gives what PostgreSQL's gives, errors (and their
 * SQLSTATEs) included. */
#include "internal.h"
#include "jsonb.h"

#include <dsa/algorithms/hash.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct { const char *name; int code; size_t lo, hi; int type; const char *args; } functions[] = {
    /* args: t text, b bytea (or text), i an integer; one letter each. */
    {"to_regclass", BUILTIN_TO_REGCLASS, 1, 1, DB_INTEGER, "t"},
    {"to_regtype", BUILTIN_TO_REGTYPE, 1, 1, DB_INTEGER, "t"},
    {"to_regnamespace", BUILTIN_TO_REGNAMESPACE, 1, 1, DB_INTEGER, "t"},
    {"to_regrole", BUILTIN_TO_REGROLE, 1, 1, DB_INTEGER, "t"},
    {"to_regproc", BUILTIN_TO_REGPROC, 1, 1, DB_TEXT, "t"},
    {"to_regprocedure", BUILTIN_TO_REGPROC, 1, 1, DB_TEXT, "t"},
    {"clock_timestamp", BUILTIN_CLOCK_TIMESTAMP, 0, 0, DB_TIMESTAMP_TZ, ""},
    {"timeofday", BUILTIN_TIMEOFDAY, 0, 0, DB_TEXT, ""},
    {"convert_from", BUILTIN_CONVERT_FROM, 2, 2, DB_TEXT, "bt"},
    {"convert_to", BUILTIN_CONVERT_TO, 2, 2, DB_BINARY, "tt"},
    {"get_byte", BUILTIN_GET_BYTE, 2, 2, DB_INTEGER, "bi"},
    {"set_byte", BUILTIN_SET_BYTE, 3, 3, DB_BINARY, "bii"},
    {"get_bit", BUILTIN_GET_BIT, 2, 2, DB_INTEGER, "bi"},
    {"set_bit", BUILTIN_SET_BIT, 3, 3, DB_BINARY, "bii"},
    {"uuidv7", BUILTIN_UUIDV7, 0, 0, DB_TEXT, ""},
    {"uuid_extract_version", BUILTIN_UUID_VERSION, 1, 1, DB_INTEGER, "t"},
    {"uuid_extract_timestamp", BUILTIN_UUID_TIMESTAMP, 1, 1, DB_TIMESTAMP_TZ, "t"},
    {"unistr", BUILTIN_UNISTR, 1, 1, DB_TEXT, "t"},
    {"to_bin", BUILTIN_TO_BIN, 1, 1, DB_TEXT, "i"},
    {"to_oct", BUILTIN_TO_OCT, 1, 1, DB_TEXT, "i"},
    {"pg_size_bytes", BUILTIN_SIZE_BYTES, 1, 1, DB_BIGINT, "t"},
    {"crc32c", BUILTIN_CRC32C, 1, 1, DB_BIGINT, "b"},
    {"uuid_send", BUILTIN_UUID_SEND, 1, 1, DB_BINARY, "t"},
    {"int2send", BUILTIN_INT2SEND, 1, 1, DB_BINARY, "i"},
    {"int4send", BUILTIN_INT4SEND, 1, 1, DB_BINARY, "i"},
    {"int8send", BUILTIN_INT8SEND, 1, 1, DB_BINARY, "i"},
    /* CAST(x AS uuid) (sql.c), never called by name. */
    {" uuid", BUILTIN_UUID_IN, 1, 1, DB_TEXT, "t"},
    /* PostgreSQL 17's, in MERGE's RETURNING list only (sql.c). */
    {"merge_action", BUILTIN_MERGE_ACTION, 0, 0, DB_TEXT, ""},
    {"pg_input_is_valid", BUILTIN_INPUT_IS_VALID, 2, 2, DB_BOOLEAN, "tt"},
    /* pg_input_error_info's message (0) and SQLSTATE (1), its FROM item's
     * columns (sql.c). */
    {"dsadb_input_error", BUILTIN_INPUT_ERROR, 3, 3, DB_TEXT, "tti"},
    /* COLLATION FOR (x), never called by name. */
    {" collation for", BUILTIN_COLLATION_FOR, 1, 1, DB_TEXT, "a"},
    /* PostgreSQL 16's and 17's; the type of random's result is its
     * arguments' (db_builtin_type), as are the arrays'. */
    {"random", BUILTIN_RANDOM_RANGE, 2, 2, DB_INTEGER, "aa"},
    {"array_shuffle", BUILTIN_ARRAY_SHUFFLE, 1, 1, DB_NULL, "a"},
    {"array_sample", BUILTIN_ARRAY_SAMPLE, 2, 2, DB_NULL, "ai"},
    {"width_bucket", BUILTIN_WIDTH_BUCKET, 2, 2, DB_INTEGER, "aa"},
    {"date_trunc", BUILTIN_DATE_TRUNC_ZONE, 3, 3, DB_TIMESTAMP_TZ, "tat"},
    {"jsonb_set_lax", BUILTIN_JSONB_SET_LAX, 3, 5, DB_JSONB, "aaaat"},
    {"pg_column_size", BUILTIN_COLUMN_SIZE, 1, 1, DB_INTEGER, "a"},
    /* pg_column_size of a column, as it lies in its row (sql.c). */
    {" pg_column_size stored", BUILTIN_COLUMN_SIZE_STORED, 1, 1, DB_INTEGER, "a"},
    /* void: an empty string here. */
    {"setseed", BUILTIN_SETSEED, 1, 1, DB_TEXT, "a"}
};

#define FUNCTION_COUNT (sizeof(functions) / sizeof(functions[0]))

int db_builtin_function(const char *name, size_t args)
{
    size_t i;
    for (i = 0; i < FUNCTION_COUNT; i++)
        if (!strcmp(functions[i].name, name) && args >= functions[i].lo && args <= functions[i].hi)
            return functions[i].code;
    return -1;
}

int db_builtin_named(const char *name)
{
    size_t i;
    for (i = 0; i < FUNCTION_COUNT; i++)
        if (!strcmp(functions[i].name, name)) return 1;
    return 0;
}

/* Those that give something new each time: never folded, never kept. The
 * catalog lookups too: what they find changes with the catalog. */
int db_builtin_volatile(int code)
{
    return code == BUILTIN_CLOCK_TIMESTAMP || code == BUILTIN_TIMEOFDAY || code == BUILTIN_UUIDV7 ||
           code == BUILTIN_MERGE_ACTION || (code >= BUILTIN_TO_REGCLASS && code <= BUILTIN_TO_REGPROC) ||
           code == BUILTIN_INPUT_IS_VALID || code == BUILTIN_INPUT_ERROR || code == BUILTIN_RANDOM_RANGE ||
           code == BUILTIN_ARRAY_SHUFFLE || code == BUILTIN_ARRAY_SAMPLE || code == BUILTIN_SETSEED;
}

static int known_type(int type)
{
    return type != DB_NULL && type != DB_UNKNOWN;
}

/* The types of PostgreSQL 16's and 17's newer functions' results, and
 * their arguments' (42883 for others). */
static db_status_t newer_type(db_t *db, int code, const db_value_t *args, size_t count, size_t offset, int *out)
{
    int a, b;
    a = count > 0 ? (int)args[0].u.basic.integer : DB_NULL;
    b = count > 1 ? (int)args[1].u.basic.integer : DB_NULL;
    switch (code) {
    case BUILTIN_RANDOM_RANGE:
        if ((known_type(a) && a != DB_INTEGER && a != DB_BIGINT && a != DB_DECIMAL) ||
            (known_type(b) && b != DB_INTEGER && b != DB_BIGINT && b != DB_DECIMAL))
            break;
        *out = a == DB_DECIMAL || b == DB_DECIMAL ? DB_DECIMAL : a == DB_BIGINT || b == DB_BIGINT ? DB_BIGINT :
               DB_INTEGER;
        return DB_OK;
    case BUILTIN_ARRAY_SHUFFLE: case BUILTIN_ARRAY_SAMPLE:
        if (known_type(a) && !db_is_array(a)) break;
        if (code == BUILTIN_ARRAY_SAMPLE && known_type(b) && b != DB_INTEGER && b != DB_BIGINT) break;
        *out = a;
        return DB_OK;
    case BUILTIN_WIDTH_BUCKET:
        if (known_type(b) && !db_is_array(b)) break;
        *out = DB_INTEGER;
        return DB_OK;
    case BUILTIN_DATE_TRUNC_ZONE:
        if ((known_type(a) && a != DB_TEXT) || (known_type(b) && !db_is_temporal(b) && b != DB_TEXT) ||
            (count > 2 && known_type((int)args[2].u.basic.integer) && (int)args[2].u.basic.integer != DB_TEXT))
            break;
        *out = DB_TIMESTAMP_TZ;
        return DB_OK;
    case BUILTIN_JSONB_SET_LAX:
        *out = DB_JSONB;
        return DB_OK;
    case BUILTIN_SIZE_PRETTY:
        if (known_type(a) && a != DB_INTEGER && a != DB_BIGINT && a != DB_DECIMAL) break;
        *out = DB_TEXT;
        return DB_OK;
    default:
        *out = DB_INTEGER;
        return DB_OK;
    }
    return db_fail_state(db, "42883", DB_TYPE, offset, "function does not exist for these argument types");
}

/* COLLATION FOR of a type that has none: PostgreSQL's error, the type
 * named as pg_typeof names it. */
static db_status_t no_collation(db_t *db, int type)
{
    static const char *const names[] = {"unknown", "integer", "boolean", "text", "bigint", "numeric", "date",
                                        "time without time zone", "timestamp without time zone",
                                        "double precision", "interval", "interval", "bytea",
                                        "time with time zone", "timestamp with time zone", "jsonb", "interval"};
    char message[120];
    int base;
    base = db_is_collection(type) ? db_element_type(type) : type;
    sprintf(message, "collations are not supported by type %s%s",
            base >= 0 && (size_t)base < sizeof(names) / sizeof(names[0]) ? names[base] : "unknown",
            db_is_collection(type) ? "[]" : "");
    return db_fail_state(db, "42804", DB_TYPE, 0, message);
}

db_status_t db_builtin_type(db_t *db, int code, const db_value_t *args, size_t count, size_t offset, int *out)
{
    size_t i;
    int type, fits;
    if (code == BUILTIN_COLLATION_FOR && count) {
        /* Known before any row: a type with no collation fails now. */
        type = (int)args[0].u.basic.integer;
        if (type != DB_NULL && type != DB_UNKNOWN && type != DB_TEXT &&
            !(db_is_collection(type) && db_element_type(type) == DB_TEXT))
            return no_collation(db, type);
    }
    if (code >= BUILTIN_RANDOM_RANGE && code <= BUILTIN_SIZE_PRETTY)
        return newer_type(db, code, args, count, offset, out);
    for (i = 0; i < FUNCTION_COUNT && functions[i].code != code; i++) continue;
    if (i == FUNCTION_COUNT) return db_fail(db, DB_ERROR, offset, "unknown built-in function");
    *out = functions[i].type;
    for (count = count < strlen(functions[i].args) ? count : strlen(functions[i].args); count--;) {
        type = (int)args[count].u.basic.integer;
        if (type == DB_NULL || type == DB_UNKNOWN) continue;
        switch (functions[i].args[count]) {
        case 'a': fits = 1; break;
        case 't': fits = type == DB_TEXT; break;
        case 'b': fits = type == DB_BINARY || type == DB_TEXT; break;
        default: fits = type == DB_INTEGER || type == DB_BIGINT; break;
        }
        if (!fits)
            return db_fail_state(db, "42883", DB_TYPE, offset, "function does not exist for these argument types");
    }
    return DB_OK;
}

/* ---- results ------------------------------------------------------------- */

static db_status_t bytes_result(db_stmt_t *s, int type, const char *data, size_t size, db_value_t *out)
{
    char *dst;
    dst = (char *)db_text_alloc(s, size + 1);
    if (!dst) return db_alloc_error(s->db);
    if (size) memcpy(dst, data, size);
    dst[size] = '\0';
    out->type = type;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = size;
    return DB_OK;
}

static db_status_t text_result(db_stmt_t *s, const char *text, db_value_t *out)
{
    return bytes_result(s, DB_TEXT, text, strlen(text), out);
}

static db_status_t integer_result(long n, db_value_t *out)
{
    out->type = DB_INTEGER;
    out->u.basic.integer = n;
    return DB_OK;
}

/* A whole number of at most 20 digits (text) as a BIGINT. */
static db_status_t bigint_result(db_t *db, const char *digits, size_t offset, db_value_t *out)
{
    int negative;
    negative = digits[0] == '-';
    return db_parse_number(db, digits + negative, strlen(digits + negative), negative, DB_BIGINT, offset, out);
}

/* ---- 64-bit numbers as two 32-bit halves (unsigned long may be 32) ------- */

typedef struct wide { unsigned long hi, lo; } wide_t;

static wide_t wide(unsigned long hi, unsigned long lo)
{
    wide_t w;
    w.hi = hi & 0xFFFFFFFFUL;
    w.lo = lo & 0xFFFFFFFFUL;
    return w;
}

static wide_t wide_add(wide_t a, wide_t b)
{
    unsigned long lo;
    lo = (a.lo + b.lo) & 0xFFFFFFFFUL;
    return wide(a.hi + b.hi + (lo < b.lo), lo);
}

static wide_t wide_sub(wide_t a, wide_t b)
{
    return wide(a.hi - b.hi - (a.lo < b.lo), a.lo - b.lo);
}

static int wide_less(wide_t a, wide_t b)
{
    return a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo);
}

/* a * m, m below 65536. */
static wide_t wide_mul(wide_t a, unsigned long m)
{
    unsigned long d0, d1, d2, d3;
    d0 = (a.lo & 0xFFFFUL) * m;
    d1 = (a.lo >> 16) * m + (d0 >> 16);
    d2 = (a.hi & 0xFFFFUL) * m + (d1 >> 16);
    d3 = (a.hi >> 16) * m + (d2 >> 16);
    return wide(((d3 & 0xFFFFUL) << 16) | (d2 & 0xFFFFUL), ((d1 & 0xFFFFUL) << 16) | (d0 & 0xFFFFUL));
}

/* a / d and its remainder, d below 65536. */
static wide_t wide_div(wide_t a, unsigned long d, unsigned long *remainder)
{
    unsigned long part[4], r, x;
    int i;
    part[0] = a.hi >> 16;
    part[1] = a.hi & 0xFFFFUL;
    part[2] = a.lo >> 16;
    part[3] = a.lo & 0xFFFFUL;
    for (i = 0, r = 0; i < 4; i++) {
        x = (r << 16) | part[i];
        part[i] = x / d;
        r = x % d;
    }
    *remainder = r;
    return wide((part[0] << 16) | part[1], (part[2] << 16) | part[3]);
}

static double wide_double(wide_t a)
{
    return (double)a.hi * 4294967296.0 + (double)a.lo;
}

/* 100-nanosecond ticks from 1582-10-15 to 1970-01-01. */
#define GREGORIAN_HI 0x01B21DD2UL
#define GREGORIAN_LO 0x13814000UL
/* dsadb's day number of 1582-10-15 and of 1970-01-01. */
#define DAY_1582 577735L
#define DAY_1970 719162L

/* ---- catalog names ------------------------------------------------------- */

/* A name as PostgreSQL's parser reads it: each part lower-cased unless
 * quoted ("A""b" is A"b), joined by dots. 0 if it is no name. */
static int read_name(const db_text_t *text, char *out, size_t room)
{
    size_t i, n;
    int any;
    n = 0;
    any = 0;
    for (i = 0; i < text->size;) {
        char c;
        c = text->data[i];
        if (c == '"') {
            for (i++; i < text->size; i++) {
                if (text->data[i] == '"') {
                    if (i + 1 < text->size && text->data[i + 1] == '"') i++;
                    else break;
                }
                if (n + 1 >= room) return 0;
                out[n++] = text->data[i];
            }
            if (i == text->size) return 0;
            i++;
        } else {
            while (i < text->size && text->data[i] != '.' && text->data[i] != '"') {
                c = text->data[i++];
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
                if (n + 1 >= room) return 0;
                out[n++] = c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
            }
        }
        any = 1;
        if (i < text->size) {
            if (text->data[i] != '.') return 0;
            if (n + 1 >= room) return 0;
            out[n++] = '.';
            i++;
        }
    }
    out[n] = '\0';
    return any && n;
}

/* to_regclass(text) and its kin: the oid, NULL when nothing has the name
 * (to_regproc: the function's name, as regproc reads). */
static db_status_t to_reg(db_stmt_t *s, int code, const db_text_t *text, db_value_t *out)
{
    static const int kinds[] = { PGF_REGCLASS, PGF_REGTYPE, PGF_REGNAMESPACE, PGF_REGROLE };
    char name[200];
    long oid;
    db_status_t status;
    if (code == BUILTIN_TO_REGTYPE) {
        /* A type's name, its words as they are: "character varying". */
        size_t i, n;
        for (i = n = 0; i < text->size && n + 1 < sizeof(name); i++) {
            char c;
            c = text->data[i];
            if (c == '"') continue;
            name[n++] = c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
        }
        name[n] = '\0';
        if (i < text->size || !n) return DB_OK;
        /* Its modifiers name the same type: varchar(10) is varchar. */
        if (strchr(name, '(')) *strchr(name, '(') = '\0';
        for (n = strlen(name); n && name[n - 1] == ' '; n--) name[n - 1] = '\0';
    } else if (!read_name(text, name, sizeof(name))) return DB_OK;
    if (code == BUILTIN_TO_REGPROC) {
        char *paren, *dot;
        paren = strchr(name, '(');
        if (paren) *paren = '\0';
        dot = strrchr(name, '.');
        if (!db_pg_regproc_known(s->db, dot ? dot + 1 : name)) return DB_OK;
        return text_result(s, dot ? dot + 1 : name, out);
    }
    status = db_pg_lookup_oid(s->db, kinds[code - BUILTIN_TO_REGCLASS], name, &oid);
    if (status == DB_NOT_FOUND) {
        db_clear_error(s->db);
        return DB_OK;
    }
    if (status != DB_OK) return status;
    return integer_result(oid, out);
}

/* ---- input checks -------------------------------------------------------- */

/* SELECT CAST (? AS type), the type's text read alone first so that it
 * can only name a type. */
static db_status_t input_cast(db_t *db, const db_text_t *type, db_stmt_t **out)
{
    char *sql;
    db_status_t status;
    *out = NULL;
    if (memchr(type->data, '\0', type->size)) return db_fail_state(db, "42601", DB_SYNTAX, 0, "invalid type name");
    status = db_type_name_check(db, type->data, type->size);
    if (status != DB_OK) return status;
    sql = (char *)db_alloc(db, type->size + 24);
    if (!sql) return db_alloc_error(db);
    memcpy(sql, "SELECT CAST(? AS ", 17);
    memcpy(sql + 17, type->data, type->size);
    memcpy(sql + 17 + type->size, "\n)", 3);
    status = db_prepare(db, sql, out);
    db_free(db, sql);
    return status;
}

/* The statement for a type, and its character type's length (0 for
 * none): the one kept for the last type, or a new one, kept in its place
 * when the type's text is short (*kept 1). */
static db_status_t input_statement(db_stmt_t *s, const db_text_t *type, db_stmt_t **out, db_column_t *limit,
                                   int *kept)
{
    db_stmt_rare_t *rare;
    db_status_t status;
    int bigint;
    if (!s->rare) s->rare = (db_stmt_rare_t *)db_arena_alloc(s, sizeof(db_stmt_rare_t));
    rare = s->rare;
    *kept = 0;
    memset(limit, 0, sizeof(*limit));
    if (rare && rare->input_cast && rare->input_serial == s->db->ddl_serial && type->size < sizeof(rare->input_type) &&
        !rare->input_type[type->size] && !memcmp(rare->input_type, type->data, type->size)) {
        *out = rare->input_cast;
        limit->char_limit = rare->input_limit;
        limit->fixed_char = rare->input_fixed;
        *kept = 1;
        return DB_OK;
    }
    status = input_cast(s->db, type, out);
    if (status != DB_OK) return status;
    db_result_wire(*out, 0, limit, &bigint);
    if (limit->type != DB_TEXT || limit->char_limit < 0) limit->char_limit = 0;
    if (!rare || type->size >= sizeof(rare->input_type)) return DB_OK;
    if (rare->input_cast) {
        db_finalize(rare->input_cast);
        *(db_stmt_t **)ds_vec_at(&s->domain_rules, rare->input_slot) = *out;
    } else if (ds_vec_push(&s->domain_rules, out) == DS_OK) {
        rare->input_slot = ds_vec_size(&s->domain_rules) - 1;
    } else {
        db_finalize(*out);
        return db_alloc_error(s->db);
    }
    rare->input_cast = *out;
    memcpy(rare->input_type, type->data, type->size);
    rare->input_type[type->size] = '\0';
    rare->input_serial = s->db->ddl_serial;
    rare->input_limit = limit->char_limit;
    rare->input_fixed = limit->fixed_char;
    *kept = 1;
    return DB_OK;
}

/* A character type's length, checked as an assignment's (9.2) rather
 * than cut as CAST cuts: what a type's input reads. */
static db_status_t input_length(db_t *db, const db_column_t *column, const db_text_t *value)
{
    size_t length, excess, i;
    if (!db_utf8_length(value, &length) || length <= (size_t)column->char_limit) return DB_OK;
    excess = length - (size_t)column->char_limit;
    for (i = 0; i < excess; i++)
        if (value->data[value->size - 1 - i] != ' ')
            return db_fail(db, DB_CONSTRAINT, 0, column->fixed_char ? "CHAR character limit exceeded" :
                           "VARCHAR character limit exceeded");
    return DB_OK;
}

/* pg_input_is_valid (text, type) (what -1) and pg_input_error_info's
 * message (0) and SQLSTATE (1): the text read as the type by SELECT CAST
 * (? AS type), run in full once and then computed from its program,
 * with a character type's length checked as its input checks it. An
 * error of the value (class 22, a domain's check, 23, the syntax of a
 * jsonpath or a tsquery, 42601, or a value not supported, 0A) is the
 * answer; any other (the type's, memory, a cancel) is the call's. */
static db_status_t input_check(db_stmt_t *s, const db_text_t *value, const db_text_t *type, int what,
                               db_value_t *out)
{
    db_t *db;
    db_stmt_t *q;
    const db_batch_t *batch;
    db_column_t limit;
    db_error_t saved;
    db_status_t status;
    int failed, kept;
    db = s->db;
    status = input_statement(s, type, &q, &limit, &kept);
    if (status != DB_OK) return status;
    status = db_bind_text(q, 1, value->data, value->size);
    if (status == DB_OK && !db_eval_projection(q, &status)) {
        status = db_execute(q);
        while (status == DB_OK) {
            status = db_next(q, &batch);
            if (status == DB_DONE) { status = DB_OK; break; }
            if (status == DB_ROW) status = DB_OK;
        }
        if (kept) db_reset(q);
    }
    if (status == DB_OK && limit.char_limit > 0) status = input_length(db, &limit, value);
    saved = db->error;
    failed = status != DB_OK && (!strncmp(saved.sqlstate, "22", 2) || !strncmp(saved.sqlstate, "23", 2) ||
                                 !strcmp(saved.sqlstate, "42601") || !strncmp(saved.sqlstate, "0A", 2));
    if (!kept) db_finalize(q);
    if (status != DB_OK && !failed) {
        db->error = saved;
        return status;
    }
    db_clear_error(db);
    if (what < 0) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = !failed;
        return DB_OK;
    }
    if (!failed) return DB_OK;
    return text_result(s, what ? saved.sqlstate : saved.message, out);
}

/* COLLATION FOR (x): the name of a string's collation, quoted as an
 * identifier; 42804 for a value of another type. */
static db_status_t collation_for(db_stmt_t *s, const db_value_t *x, db_value_t *out)
{
    char name[80];
    size_t i;
    if (db_is_collection(x->type) && db_element_type(x->type) == DB_TEXT) return text_result(s, "\"default\"", out);
    if (x->type != DB_TEXT && x->type != DB_NULL) return no_collation(s->db, (int)x->type);
    if (x->type == DB_NULL || (x->zone & 0xFF00) != DB_COLLATE_TAG) return text_result(s, "\"default\"", out);
    /* PostgreSQL's name for code point order; the rest are dsadb's. */
    if ((x->zone & 0x7F) == DB_COLLATE_DEFAULT) return text_result(s, "\"C\"", out);
    sprintf(name, "\"%.60s\"", db_collation_name(x->zone));
    for (i = 1; name[i]; i++) if (name[i] >= 'A' && name[i] <= 'Z') name[i] = (char)(name[i] - 'A' + 'a');
    return text_result(s, name, out);
}

/* ---- PostgreSQL 16's and 17's newer functions --------------------------- */

static unsigned long random64(db_t *db)
{
    unsigned long hi;
    hi = db_random32(db);
    return ((hi << 16) << 16) | db_random32(db);
}

/* A uniform draw in [0, range], range up to every unsigned long. */
static unsigned long random_below(db_t *db, unsigned long range)
{
    unsigned long r, limit;
    if (range == (unsigned long)-1) return random64(db);
    limit = (unsigned long)-1 - ((unsigned long)-1 % (range + 1));
    do r = random64(db);
    while (r >= limit && limit);
    return r % (range + 1);
}

/* A NUMERIC's digits with its scale: the text, the point dropped and
 * the fraction padded to scale, into digits (sign apart). */
static size_t scaled_digits(const db_value_t *v, int scale, char *digits, int *negative)
{
    char text[DB_PRECISION + 8], *p;
    size_t n, k;
    int fraction;
    db_format_number(v, text);
    p = text;
    *negative = *p == '-';
    if (*negative) p++;
    n = 0;
    for (; *p && *p != '.'; p++) digits[n++] = *p;
    fraction = 0;
    if (*p == '.')
        for (p++; *p; p++, fraction++) digits[n++] = *p;
    for (; fraction < scale; fraction++) digits[n++] = '0';
    /* No leading zeros, one digit at least. */
    for (k = 0; k + 1 < n && digits[k] == '0'; k++) {}
    memmove(digits, digits + k, n - k);
    n -= k;
    digits[n] = '\0';
    return n;
}

static int value_scale(const db_value_t *v)
{
    char text[DB_PRECISION + 8], *point;
    db_format_number(v, text);
    point = strchr(text, '.');
    return point ? (int)strlen(point + 1) : 0;
}

/* random(min, max) of NUMERICs: min plus a uniform draw of the values at
 * the larger scale up to max - min, digit by digit, a draw past the range
 * drawn again. */
static db_status_t random_numeric(db_stmt_t *s, const db_value_t *lo, const db_value_t *hi, size_t offset,
                                  db_value_t *out)
{
    db_t *db;
    db_value_t range, step, low, high;
    char digits[DB_PRECISION + 8], drawn[DB_PRECISION + 8];
    size_t n, i;
    int scale, negative, tries;
    db_status_t status;
    db = s->db;
    low = *lo;
    high = *hi;
    db_widen(&low, DB_DECIMAL);
    db_widen(&high, DB_DECIMAL);
    scale = value_scale(&low) > value_scale(&high) ? value_scale(&low) : value_scale(&high);
    status = db_numeric_op(db, OP_SUB, &high, &low, offset, &range);
    if (status != DB_OK) return status;
    n = scaled_digits(&range, scale, digits, &negative);
    for (tries = 0; tries < 1000; tries++) {
        for (i = 0; i < n; i++) drawn[i] = (char)('0' + random_below(db, 9));
        drawn[n] = '\0';
        if (memcmp(drawn, digits, n) <= 0) break;
    }
    if (scale) {
        /* The draw scaled back: its last `scale` digits the fraction. */
        char text[DB_PRECISION + 16];
        size_t whole;
        whole = n > (size_t)scale ? n - (size_t)scale : 0;
        memcpy(text, "0", 2);
        if (whole) memcpy(text, drawn, whole);
        i = whole ? whole : 1;
        text[i++] = '.';
        if ((size_t)scale > n) {
            memset(text + i, '0', (size_t)scale - n);
            i += (size_t)scale - n;
            memcpy(text + i, drawn, n);
            i += n;
        } else {
            memcpy(text + i, drawn + whole, (size_t)scale);
            i += (size_t)scale;
        }
        text[i] = '\0';
        status = db_parse_number(db, text, i, 0, DB_DECIMAL, offset, &step);
    } else status = db_parse_number(db, drawn, n, 0, DB_DECIMAL, offset, &step);
    if (status != DB_OK) return status;
    return db_numeric_op(db, OP_ADD, &low, &step, offset, out);
}

/* An INTEGER's or a BIGINT's value; 0 for one past a long. */
static int long_of(const db_value_t *v, long *out)
{
    char text[DB_PRECISION + 8], *p;
    unsigned long n, limit;
    int negative;
    if (v->type == DB_INTEGER) {
        *out = v->u.basic.integer;
        return 1;
    }
    db_format_number(v, text);
    p = text;
    negative = *p == '-';
    if (negative) p++;
    limit = negative ? (unsigned long)LONG_MAX + 1UL : (unsigned long)LONG_MAX;
    for (n = 0; *p >= '0' && *p <= '9'; p++) {
        if (n > (limit - (unsigned long)(*p - '0')) / 10UL) return 0;
        n = n * 10UL + (unsigned long)(*p - '0');
    }
    if (*p) return 0;
    *out = negative ? (long)(0UL - n) : (long)n;
    return 1;
}

/* PostgreSQL 17's random(min, max): a uniform draw in [min, max], of the
 * arguments' type; 22023 when min > max. */
static db_status_t random_range(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    long lo, hi;
    unsigned long draw;
    if (db_compare_values(&args[0], &args[1]) > 0)
        return db_fail_state(s->db, "22023", DB_RANGE, ins->offset,
                             "lower bound must be less than or equal to upper bound");
    if (ins->result_type == DB_DECIMAL || args[0].type == DB_DECIMAL || args[1].type == DB_DECIMAL)
        return random_numeric(s, &args[0], &args[1], ins->offset, out);
    if (!long_of(&args[0], &lo) || !long_of(&args[1], &hi))
        return db_fail(s->db, DB_RANGE, ins->offset, "bigint out of range");
    draw = random_below(s->db, (unsigned long)hi - (unsigned long)lo);
    lo = (long)((unsigned long)lo + draw);
    if (ins->result_type == DB_BIGINT || args[0].type == DB_BIGINT || args[1].type == DB_BIGINT) {
        char digits[24];
        sprintf(digits, "%ld", lo);
        return bigint_result(s->db, digits, ins->offset, out);
    }
    return integer_result(lo, out);
}

/* array_shuffle(a) and array_sample(a, n): its elements in a random
 * order, all or n of them (22023 for n past the cardinality). */
static db_status_t array_draw(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int sample,
                              db_value_t *out)
{
    db_value_t *elements, swap;
    size_t count, i, j, keep;
    long n;
    char message[80];
    db_status_t status;
    status = db_collection_unpack(s->db, &args[0], &elements, &count);
    if (status != DB_OK) return status;
    keep = count;
    if (sample) {
        n = args[1].u.basic.integer;
        if (n < 0 || (unsigned long)n > (unsigned long)count) {
            db_free(s->db, elements);
            sprintf(message, "sample size must be between 0 and %lu", (unsigned long)count);
            return db_fail_state(s->db, "22023", DB_RANGE, ins->offset, message);
        }
        keep = (size_t)n;
    }
    /* Fisher and Yates, the first keep places drawn. */
    for (i = 0; i < keep && i + 1 < count; i++) {
        j = i + (size_t)random_below(s->db, (unsigned long)(count - 1 - i));
        swap = elements[i];
        elements[i] = elements[j];
        elements[j] = swap;
    }
    status = db_collection_pack(s->db, s, (int)args[0].type, elements, keep, out);
    db_free(s->db, elements);
    return status;
}

/* width_bucket(operand, thresholds): how many of the thresholds, sorted
 * ascending, the operand reaches (a binary search, as PostgreSQL's). */
static db_status_t bucket_of(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t *t;
    size_t count, lo, hi, mid, i;
    db_status_t status;
    status = db_collection_unpack(s->db, &args[1], &t, &count);
    if (status != DB_OK) return status;
    for (i = 0; i < count; i++)
        if (t[i].type == DB_NULL) {
            db_free(s->db, t);
            return db_fail_state(s->db, "22004", DB_CONSTRAINT, ins->offset, "thresholds array must not contain NULLs");
        }
    lo = 0;
    hi = count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (db_compare_values(&args[0], &t[mid]) < 0) hi = mid;
        else lo = mid + 1;
    }
    db_free(s->db, t);
    return integer_result((long)lo, out);
}

/* date_trunc(field, timestamptz, zone): truncated where the zone keeps
 * its clocks, as the session's zone would were it that one. */
static db_status_t trunc_zoned(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_t *db;
    db_instruction_t call;
    db_value_t part[2], shown;
    const struct db_zone *named, *kept_named;
    int zone, kept_zone, local_zone;
    char message[160];
    db_status_t status;
    db = s->db;
    named = NULL;
    zone = 0;
    if (!db_zone_text(args[2].u.basic.text.data, args[2].u.basic.text.size, &zone) &&
        !(named = db_zone_find(db, args[2].u.basic.text.data, args[2].u.basic.text.size))) {
        sprintf(message, "time zone \"%.*s\" not recognized",
                (int)(args[2].u.basic.text.size < 100 ? args[2].u.basic.text.size : 100), args[2].u.basic.text.data);
        return db_fail_state(db, "22023", DB_RANGE, ins->offset, message);
    }
    part[0] = args[0];
    part[1] = args[1];
    if (!db_has_zone(part[1].type)) {
        /* A timestamp or a date: the instant it is in the session's zone. */
        db_value_t local;
        local = args[1];
        if (local.type == DB_DATE) {
            local.type = DB_TIMESTAMP;
            local.u.temporal.second = local.u.temporal.microsecond = 0;
        }
        status = db_zone_from_local(db, &local, db_session_minutes_for(db, &local), ins->offset, &part[1]);
        if (status != DB_OK) return status;
    }
    /* The instant as the zone's clocks show it. */
    local_zone = named ? db_zone_minutes_at(db, named, &part[1]) : zone;
    status = db_zone_shift(db, &part[1], local_zone, ins->offset, &shown);
    if (status != DB_OK) return status;
    part[1] = shown;
    memset(&call, 0, sizeof(call));
    call.op = OP_DATE_TRUNC;
    call.index = 2;
    call.offset = ins->offset;
    call.result_type = DB_TIMESTAMP_TZ;
    kept_zone = db->session_zone;
    kept_named = db->session_named;
    db->session_zone = named ? kept_zone : zone;
    db->session_named = named;
    status = db_temporal_function(db, &call, part, out);
    db->session_zone = kept_zone;
    db->session_named = kept_named;
    if (status != DB_OK || out->type != DB_TIMESTAMP_TZ) return status;
    /* Shown, as any instant, in the session's zone. */
    part[0] = *out;
    return db_zone_shift(db, &part[0], db_session_minutes_at(db, &part[0]), ins->offset, out);
}

/* jsonb_set_lax's edit of the document part[0] at the path part[1] with
 * the value part[2], create in part[3]: jsonb_set's, or for a NULL value
 * what the treatment says. */
static db_status_t lax_edit(db_stmt_t *s, const db_instruction_t *ins, db_value_t *part, const db_value_t *args,
                            db_value_t *out)
{
    static const char *const treatments[] = {"use_json_null", "delete_key", "return_target", "raise_exception"};
    db_instruction_t call;
    db_value_t null_value;
    const char *treatment;
    size_t n;
    int which;
    db_status_t status;
    memset(&call, 0, sizeof(call));
    call.offset = ins->offset;
    call.result_type = DB_JSONB;
    call.op = OP_JSONB_SET;
    call.index = 4;
    if (part[2].type != DB_NULL) return db_jsonb_function(s, &call, part, out);
    treatment = ins->index > 4 ? args[4].u.basic.text.data : "use_json_null";
    n = ins->index > 4 ? args[4].u.basic.text.size : strlen(treatment);
    for (which = 0; which < 4 && (strlen(treatments[which]) != n || memcmp(treatments[which], treatment, n)); which++)
        continue;
    if (which == 4)
        return db_fail_state(s->db, "22023", DB_RANGE, ins->offset, "null_value_treatment must be \"delete_key\", "
                             "\"return_target\", \"use_json_null\", or \"raise_exception\"");
    if (which == 3) return db_fail_state(s->db, "22004", DB_CONSTRAINT, ins->offset, "JSON value must not be null");
    if (which == 2) return bytes_result(s, DB_JSONB, part[0].u.basic.text.data, part[0].u.basic.text.size, out);
    if (which == 1) {
        call.op = OP_JSONB_DELETE_PATH;
        call.index = 2;
        return db_jsonb_function(s, &call, part, out);
    }
    status = db_jsonb_value(s->db, "null", 4, ins->offset, &null_value);
    if (status != DB_OK) return status;
    part[2] = null_value;
    status = db_jsonb_function(s, &call, part, out);
    db_free(s->db, (void *)null_value.u.basic.text.data);
    return status;
}

/* jsonb_set_lax(target, path, value[, create[, treatment]]): jsonb_set,
 * and for a NULL value what treatment says: use_json_null (the default),
 * delete_key, return_target or raise_exception. Text arguments are read
 * as their types: the documents as jsonb, the path as text[]. */
static db_status_t set_lax(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t part[4];
    void *held[2];
    size_t i;
    db_status_t status;
    for (i = 0; i < ins->index; i++)
        if (i != 2 && args[i].type == DB_NULL) return DB_OK;
    part[0] = args[0];
    part[1] = args[1];
    part[2] = args[2];
    if (ins->index > 3) part[3] = args[3];
    else {
        db_value_clear(&part[3]);
        part[3].type = DB_BOOLEAN;
        part[3].u.basic.integer = 1;
    }
    held[0] = held[1] = NULL;
    status = DB_OK;
    if (part[0].type == DB_TEXT) {
        status = db_jsonb_value(s->db, args[0].u.basic.text.data, args[0].u.basic.text.size, ins->offset, &part[0]);
        held[0] = (void *)part[0].u.basic.text.data;
    }
    if (status == DB_OK && part[1].type == DB_TEXT) {
        db_column_t path;
        memset(&path, 0, sizeof(path));
        path.type = (db_type_t)(DB_ARRAY + DB_TEXT);
        status = db_collection_literal(s, &path, args[1].u.basic.text.data, args[1].u.basic.text.size, &part[1]);
    }
    if (status == DB_OK && part[2].type == DB_TEXT) {
        status = db_jsonb_value(s->db, args[2].u.basic.text.data, args[2].u.basic.text.size, ins->offset, &part[2]);
        held[1] = (void *)part[2].u.basic.text.data;
    }
    if (status == DB_OK) status = lax_edit(s, ins, part, args, out);
    db_free(s->db, held[0]);
    db_free(s->db, held[1]);
    return status;
}

/* ---- the clock ----------------------------------------------------------- */

/* timeofday(): the time as PostgreSQL writes it, "Tue Dec 29 10:15:02.123456
 * 2026 UTC", in the session's time zone. */
static db_status_t time_of_day(db_stmt_t *s, db_value_t *out)
{
    static const char *const days[] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
    static const char *const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct",
                                          "Nov", "Dec" };
    db_temporal_t utc;
    db_value_t local, zoned;
    long year, month, day, zone;
    char text[80], name[16];
    db_status_t status;
    status = db_read_clock(s->db, &utc);
    if (status != DB_OK) return status;
    local = db_clock_value(s->db, DB_TIMESTAMP, utc);
    zoned = db_clock_value(s->db, DB_TIMESTAMP_TZ, utc);
    zone = zoned.zone;
    db_decode_date(local.u.temporal.day, &year, &month, &day);
    if (!zone) strcpy(name, "UTC");
    else if (zone % 60) sprintf(name, "%c%02ld%02ld", zone < 0 ? '-' : '+', labs(zone) / 60, labs(zone) % 60);
    else sprintf(name, "%c%02ld", zone < 0 ? '-' : '+', labs(zone) / 60);
    sprintf(text, "%s %s %02ld %02ld:%02ld:%02ld.%06ld %ld %s", days[local.u.temporal.day % 7], months[month - 1],
            day, local.u.temporal.second / 3600, local.u.temporal.second / 60 % 60, local.u.temporal.second % 60,
            local.u.temporal.microsecond, year, name);
    return text_result(s, text, out);
}

/* ---- encodings ----------------------------------------------------------- */

enum { ENC_UTF8, ENC_LATIN1, ENC_WIN1252, ENC_ASCII };

/* WIN1252's 0x80 to 0x9F (0: none). */
static const unsigned short win1252[32] = {
    0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
    0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E,
    0x0178
};

/* An encoding's name as PostgreSQL matches it: letters and digits, case
 * ignored ("utf-8", "UTF8", "Latin1", "ISO_8859_1"); -1 if unknown. */
static int encoding_named(const db_text_t *name)
{
    static const struct { const char *name; int code; } names[] = {
        {"utf8", ENC_UTF8}, {"unicode", ENC_UTF8}, {"latin1", ENC_LATIN1}, {"iso88591", ENC_LATIN1},
        {"l1", ENC_LATIN1}, {"win1252", ENC_WIN1252}, {"windows1252", ENC_WIN1252}, {"cp1252", ENC_WIN1252},
        {"sqlascii", ENC_ASCII}
    };
    char plain[32];
    size_t i, n;
    for (i = n = 0; i < name->size; i++) {
        char c;
        c = name->data[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) continue;
        if (n + 1 >= sizeof(plain)) return -1;
        plain[n++] = c;
    }
    plain[n] = '\0';
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(names[i].name, plain)) return names[i].code;
    return -1;
}

static db_status_t bad_encoding(db_t *db, const char *which, const db_text_t *name, size_t offset)
{
    char message[120];
    sprintf(message, "invalid %s encoding name \"%.*s\"", which, (int)(name->size < 60 ? name->size : 60), name->data);
    return db_fail_state(db, "22023", DB_RANGE, offset, message);
}

/* The length of the valid UTF-8 character at p (none past n: 0), as
 * PostgreSQL's verifier reads it: no NUL, overlong form or surrogate. */
static size_t utf8_valid(const unsigned char *p, size_t n)
{
    size_t length, i;
    unsigned long c;
    if (!n || !p[0]) return 0;
    if (p[0] < 0x80) return 1;
    length = p[0] >= 0xF0 ? 4 : p[0] >= 0xE0 ? 3 : p[0] >= 0xC2 ? 2 : 0;
    if (!length || length > n || p[0] > 0xF4) return 0;
    c = p[0] & (length == 2 ? 0x1FUL : length == 3 ? 0x0FUL : 0x07UL);
    for (i = 1; i < length; i++) {
        if ((p[i] & 0xC0) != 0x80) return 0;
        c = (c << 6) | (p[i] & 0x3FUL);
    }
    if ((length == 3 && (c < 0x800 || (c >= 0xD800 && c <= 0xDFFF))) || (length == 4 && (c < 0x10000 || c > 0x10FFFF)))
        return 0;
    return length;
}

static db_status_t invalid_sequence(db_t *db, const char *encoding, const unsigned char *p, size_t n, size_t offset)
{
    char message[160];
    size_t i, used;
    used = sprintf(message, "invalid byte sequence for encoding \"%s\":", encoding);
    for (i = 0; i < n && i < 4; i++) used += sprintf(message + used, " 0x%02x", p[i]);
    return db_fail_state(db, "22021", DB_TYPE, offset, message);
}

/* convert_from(bytes, encoding): the text they encode. */
static db_status_t convert_from(db_stmt_t *s, const db_text_t *bytes, const db_text_t *name, size_t offset,
                                db_value_t *out)
{
    const unsigned char *p;
    char *dst;
    size_t i, n, step;
    int encoding;
    encoding = encoding_named(name);
    if (encoding < 0) return bad_encoding(s->db, "source", name, offset);
    p = (const unsigned char *)bytes->data;
    if (encoding == ENC_UTF8 || encoding == ENC_ASCII) {
        for (i = 0; i < bytes->size; i += step) {
            step = utf8_valid(p + i, bytes->size - i);
            if (!step)
                return invalid_sequence(s->db, "UTF8", p + i, bytes->size - i < 4 ? bytes->size - i : 4, offset);
        }
        return bytes_result(s, DB_TEXT, bytes->data, bytes->size, out);
    }
    if (bytes->size > DB_NONE / 3 - 1) return db_fail(s->db, DB_LIMIT, offset, "convert_from's text is too long");
    dst = (char *)db_text_alloc(s, bytes->size * 3 + 1);
    if (!dst) return db_alloc_error(s->db);
    for (i = n = 0; i < bytes->size; i++) {
        unsigned long c;
        c = p[i];
        if (!c) return invalid_sequence(s->db, encoding == ENC_LATIN1 ? "LATIN1" : "WIN1252", p + i, 1, offset);
        if (encoding == ENC_WIN1252 && c >= 0x80 && c < 0xA0) {
            c = win1252[c - 0x80];
            if (!c) {
                char message[160];
                sprintf(message, "character with byte sequence 0x%02x in encoding \"WIN1252\" has no equivalent in "
                        "encoding \"UTF8\"", p[i]);
                return db_fail_state(s->db, "22P05", DB_TYPE, offset, message);
            }
        }
        n += db_utf8_put(c, dst + n);
    }
    dst[n] = '\0';
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = n;
    return DB_OK;
}

/* convert_to(text, encoding): its bytes in the encoding. */
static db_status_t convert_to(db_stmt_t *s, const db_text_t *text, const db_text_t *name, size_t offset,
                              db_value_t *out)
{
    char *dst;
    size_t at, n, start, k;
    int encoding;
    encoding = encoding_named(name);
    if (encoding < 0) return bad_encoding(s->db, "destination", name, offset);
    if (encoding == ENC_UTF8 || encoding == ENC_ASCII) return bytes_result(s, DB_BINARY, text->data, text->size, out);
    dst = (char *)db_text_alloc(s, text->size + 1);
    if (!dst) return db_alloc_error(s->db);
    for (at = n = 0; at < text->size;) {
        unsigned long c;
        start = at;
        c = db_utf8_next(text, &at);
        if (c >= 0x80 && !(encoding == ENC_LATIN1 && c <= 0xFF) &&
            !(encoding == ENC_WIN1252 && c >= 0xA0 && c <= 0xFF)) {
            for (k = 0; encoding == ENC_WIN1252 && k < 32 && win1252[k] != c; k++) continue;
            if (encoding == ENC_WIN1252 && k < 32 && c) c = 0x80 + k;
            else {
                char message[200];
                size_t used, i;
                used = sprintf(message, "character with byte sequence");
                for (i = start; i < at && i < start + 4; i++)
                    used += sprintf(message + used, " 0x%02x", (unsigned char)text->data[i]);
                sprintf(message + used, " in encoding \"UTF8\" has no equivalent in encoding \"%s\"",
                        encoding == ENC_LATIN1 ? "LATIN1" : "WIN1252");
                return db_fail_state(s->db, "22P05", DB_TYPE, offset, message);
            }
        }
        dst[n++] = (char)c;
    }
    dst[n] = '\0';
    out->type = DB_BINARY;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = n;
    return DB_OK;
}

/* ---- bytes and bits ------------------------------------------------------ */

static int long_arg(const db_value_t *v, long *n)
{
    if (db_value_long(v, n)) return 1;
    *n = v->type == DB_BIGINT && v->u.num.negative ? -1 : 0x7FFFFFFFL;
    return 0;
}

static db_status_t out_of_range(db_t *db, long index, size_t limit, size_t offset)
{
    char message[100];
    sprintf(message, "index %ld out of valid range, 0..%ld", index, (long)limit - 1);
    return db_fail_state(db, "2202E", DB_RANGE, offset, message);
}

/* get_byte, set_byte, get_bit and set_bit: bit n is bit n % 8 of byte
 * n / 8, counted from the least significant, as PostgreSQL counts. */
static db_status_t byte_or_bit(db_stmt_t *s, int code, const db_value_t *args, size_t offset, db_value_t *out)
{
    const db_text_t *bytes;
    long index, value;
    size_t limit, byte;
    char *copy;
    int bit;
    bytes = &args[0].u.basic.text;
    bit = code == BUILTIN_GET_BIT || code == BUILTIN_SET_BIT;
    limit = bit ? bytes->size * 8 : bytes->size;
    if (!long_arg(&args[1], &index) || index < 0 || (size_t)index >= limit)
        return out_of_range(s->db, index, limit, offset);
    byte = bit ? (size_t)index / 8 : (size_t)index;
    if (code == BUILTIN_GET_BYTE) return integer_result((unsigned char)bytes->data[byte], out);
    if (code == BUILTIN_GET_BIT) return integer_result(((unsigned char)bytes->data[byte] >> (index % 8)) & 1, out);
    if (!long_arg(&args[2], &value)) value = -1;
    if (bit && value != 0 && value != 1)
        return db_fail_state(s->db, "22023", DB_RANGE, offset, "new bit must be 0 or 1");
    if (bytes_result(s, DB_BINARY, bytes->data, bytes->size, out) != DB_OK) return db_alloc_error(s->db);
    copy = (char *)out->u.basic.text.data;
    if (!bit) copy[byte] = (char)(value & 0xFF);
    else if (value) copy[byte] = (char)((unsigned char)copy[byte] | (1U << (index % 8)));
    else copy[byte] = (char)((unsigned char)copy[byte] & ~(1U << (index % 8)));
    return DB_OK;
}

/* ---- UUIDs --------------------------------------------------------------- */

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* A UUID's 16 bytes, as PostgreSQL's input reads it: braces around it or
 * not, a hyphen after any group of four digits. */
int db_uuid_read(const db_text_t *text, unsigned char *b)
{
    size_t i, at, end;
    int high, low;
    at = 0;
    end = text->size;
    if (end && text->data[0] == '{') {
        if (text->data[end - 1] != '}') return 0;
        at = 1;
        end--;
    }
    for (i = 0; i < 16; i++) {
        if (at + 2 > end) return 0;
        high = hex_value(text->data[at]);
        low = hex_value(text->data[at + 1]);
        if (high < 0 || low < 0) return 0;
        b[i] = (unsigned char)(high * 16 + low);
        at += 2;
        if (i % 2 == 1 && i < 15 && at < end && text->data[at] == '-') at++;
    }
    return at == end;
}

void db_uuid_write(const unsigned char *b, char *out)
{
    static const char hex[] = "0123456789abcdef";
    size_t i, n;
    for (i = n = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
        out[n++] = hex[b[i] >> 4];
        out[n++] = hex[b[i] & 15];
    }
    out[n] = '\0';
}

static db_status_t bad_uuid(db_t *db, const db_text_t *text, size_t offset)
{
    char message[120];
    sprintf(message, "invalid input syntax for type uuid: \"%.*s\"", (int)(text->size < 60 ? text->size : 60),
            text->data);
    return db_fail_state(db, "22P02", DB_TYPE, offset, message);
}

/* The clock in 100-nanosecond ticks from 1582-10-15, never twice the same
 * nor going back for a database's time-based UUIDs (CQL's timeuuid
 * keeps the same count): at least step ticks past the last one. */
static db_status_t uuid_ticks(db_t *db, unsigned long step, wide_t *out)
{
    db_temporal_t now;
    wide_t ticks, last;
    db_status_t status;
    status = db_read_clock(db, &now);
    if (status != DB_OK) return status;
    ticks = wide_mul(wide_mul(wide(0, (unsigned long)(now.day - DAY_1582)), 675), 128);
    ticks = wide_add(ticks, wide(0, (unsigned long)now.second));
    ticks = wide_mul(wide_mul(ticks, 10000), 1000);
    ticks = wide_add(ticks, wide(0, (unsigned long)now.microsecond * 10UL));
    last = wide(db->cql_ticks_hi, db->cql_ticks_lo);
    if (wide_less(ticks, wide_add(last, wide(0, step)))) ticks = wide_add(last, wide(0, step));
    db->cql_ticks_hi = ticks.hi;
    db->cql_ticks_lo = ticks.lo;
    *out = ticks;
    return DB_OK;
}

/* uuidv7(): RFC 9562's version 7, as PostgreSQL 18 makes it: 48 bits of
 * Unix milliseconds, 12 of the millisecond's fraction, 62 random bits;
 * each later than the one before (three ticks, past 1/4096 ms). */
static db_status_t uuid_v7(db_stmt_t *s, db_value_t *out)
{
    unsigned char b[16];
    char text[37];
    wide_t ticks, ms;
    unsigned long rest, fraction, r;
    size_t i;
    db_status_t status;
    r = 0;
    status = uuid_ticks(s->db, 3, &ticks);
    if (status != DB_OK) return status;
    ms = wide_div(wide_sub(ticks, wide(GREGORIAN_HI, GREGORIAN_LO)), 10000, &rest);
    fraction = rest * 4096UL / 10000UL;
    b[0] = (unsigned char)(ms.hi >> 8);
    b[1] = (unsigned char)ms.hi;
    for (i = 0; i < 4; i++) b[2 + i] = (unsigned char)(ms.lo >> (24 - 8 * i));
    b[6] = (unsigned char)(0x70 | (fraction >> 8));
    b[7] = (unsigned char)fraction;
    for (i = 8; i < 16; i++) {
        if (i % 4 == 0) r = db_random32(s->db);
        else r >>= 8;
        b[i] = (unsigned char)r;
    }
    b[8] = (unsigned char)(0x80 | (b[8] & 0x3F));
    db_uuid_write(b, text);
    return text_result(s, text, out);
}

/* uuid_extract_timestamp: a version 1 UUID's 60-bit time (to the
 * microsecond) or a version 7's milliseconds; NULL for the others. */
static db_status_t uuid_time(db_stmt_t *s, const unsigned char *b, db_value_t *out)
{
    db_temporal_t t;
    double seconds, days;
    long micro, last;
    if ((b[8] & 0xC0) != 0x80) return DB_OK;
    if (b[6] >> 4 == 7) {
        double ms;
        ms = ((double)b[0] * 1099511627776.0 + (double)b[1] * 4294967296.0 +
              (double)(((unsigned long)b[2] << 24) | ((unsigned long)b[3] << 16) | ((unsigned long)b[4] << 8) | b[5]));
        seconds = floor(ms / 1000.0);
        micro = (long)(ms - seconds * 1000.0) * 1000L;
        days = floor(seconds / 86400.0);
        t.day = DAY_1970 + (long)days;
        t.second = (long)(seconds - days * 86400.0);
    } else if (b[6] >> 4 == 1) {
        wide_t ticks, whole;
        unsigned long r1, r2, r3;
        ticks = wide((((unsigned long)b[6] & 0x0F) << 24) | ((unsigned long)b[7] << 16) | ((unsigned long)b[4] << 8) |
                     b[5], ((unsigned long)b[0] << 24) | ((unsigned long)b[1] << 16) | ((unsigned long)b[2] << 8) |
                     b[3]);
        whole = wide_div(wide_div(ticks, 10000, &r1), 1000, &r2);
        micro = (long)((r2 * 10000UL + r1) / 10UL);
        whole = wide_div(wide_div(whole, 675, &r3), 128, &r1);
        /* seconds = whole * 86400 + r1 * 675 + r3 */
        t.day = DAY_1582 + (long)wide_double(whole);
        t.second = (long)(r1 * 675UL + r3);
    } else return DB_OK;
    if (!db_encode_date(9999, 12, 31, &last) || t.day > last)
        return db_fail_state(s->db, "22008", DB_RANGE, 0, "timestamp out of range");
    t.microsecond = micro;
    *out = db_clock_value(s->db, DB_TIMESTAMP_TZ, t);
    return DB_OK;
}

/* int2send, int4send and int8send: the number's bytes, most significant
 * first, as PostgreSQL's binary send functions write them. */
static db_status_t number_send(db_stmt_t *s, int code, const db_value_t *v, size_t offset, db_value_t *out)
{
    unsigned char b[8];
    wide_t w;
    size_t size, i;
    int k;
    size = code == BUILTIN_INT2SEND ? 2 : code == BUILTIN_INT4SEND ? 4 : 8;
    if (v->type == DB_INTEGER) {
        long n;
        n = v->u.basic.integer;
        if ((size == 2 && (n < -32768L || n > 32767L)))
            return db_fail_state(s->db, "22003", DB_RANGE, offset, "smallint out of range");
        w = wide(n < 0 ? 0xFFFFFFFFUL : 0, (unsigned long)n & 0xFFFFFFFFUL);
    } else {
        for (k = DB_PRECISION / 2 - 1, w = wide(0, 0); k >= 0; k--)
            w = wide_add(wide_mul(w, 100), wide(0, v->u.num.pair[k]));
        if (v->u.num.negative) w = wide_sub(wide(0, 0), w);
        if (size < 8 && !((w.hi == 0 && w.lo < 0x80000000UL) || (w.hi == 0xFFFFFFFFUL && w.lo >= 0x80000000UL)))
            return db_fail_state(s->db, "22003", DB_RANGE, offset,
                                 size == 2 ? "smallint out of range" : "integer out of range");
        if (size == 2 && !((w.lo & 0xFFFFFFFFUL) < 0x8000UL || (w.lo & 0xFFFFFFFFUL) >= 0xFFFF8000UL))
            return db_fail_state(s->db, "22003", DB_RANGE, offset, "smallint out of range");
    }
    for (i = 0; i < 8; i++) b[i] = (unsigned char)((i < 4 ? w.hi : w.lo) >> (24 - 8 * (i % 4)));
    return bytes_result(s, DB_BINARY, (const char *)b + 8 - size, size, out);
}

/* ---- text ---------------------------------------------------------------- */

static db_status_t bad_escape(db_t *db, size_t offset)
{
    return db_fail_state(db, "22025", DB_TYPE, offset,
                         "invalid Unicode escape: Unicode escapes must be \\XXXX, \\+XXXXXX, \\uXXXX, or \\UXXXXXXXX");
}

/* unistr(text): \XXXX, \+XXXXXX, \uXXXX and \UXXXXXXXX as their
 * characters (a surrogate pair as one), \\ as a backslash. */
static db_status_t unistr(db_stmt_t *s, const db_text_t *text, size_t offset, db_value_t *out)
{
    char *dst;
    size_t i, n, digits, k;
    unsigned long c, pending;
    dst = (char *)db_text_alloc(s, text->size + 1);
    if (!dst) return db_alloc_error(s->db);
    pending = 0;
    for (i = n = 0; i < text->size;) {
        if (text->data[i] != '\\') {
            if (pending) return bad_escape(s->db, offset);
            dst[n++] = text->data[i++];
            continue;
        }
        if (i + 1 < text->size && text->data[i + 1] == '\\') {
            if (pending) return bad_escape(s->db, offset);
            dst[n++] = '\\';
            i += 2;
            continue;
        }
        i++;
        digits = 4;
        if (i < text->size && text->data[i] == '+') { digits = 6; i++; }
        else if (i < text->size && text->data[i] == 'u') i++;
        else if (i < text->size && text->data[i] == 'U') { digits = 8; i++; }
        if (i + digits > text->size) return bad_escape(s->db, offset);
        for (k = 0, c = 0; k < digits; k++) {
            int v;
            v = hex_value(text->data[i + k]);
            if (v < 0) return bad_escape(s->db, offset);
            c = c * 16 + (unsigned long)v;
        }
        i += digits;
        if (pending) {
            if (c < 0xDC00 || c > 0xDFFF) return bad_escape(s->db, offset);
            c = 0x10000 + ((pending - 0xD800) << 10) + (c - 0xDC00);
            pending = 0;
        } else if (c >= 0xD800 && c <= 0xDBFF) {
            pending = c;
            continue;
        } else if (c >= 0xDC00 && c <= 0xDFFF) return bad_escape(s->db, offset);
        if (c > 0x10FFFF || !c) {
            char message[80];
            sprintf(message, "invalid Unicode code point: %04lX", c);
            return db_fail_state(s->db, "22025", DB_TYPE, offset, message);
        }
        n += db_utf8_put(c, dst + n);
    }
    if (pending) return bad_escape(s->db, offset);
    dst[n] = '\0';
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = n;
    return DB_OK;
}

/* to_bin and to_oct: an INTEGER's 32 bits, a BIGINT's 64, a negative
 * number's two's complement, as PostgreSQL 17 writes them. */
static db_status_t to_base(db_stmt_t *s, const db_value_t *v, unsigned long bits, db_value_t *out)
{
    char buffer[72], text[72];
    wide_t w;
    size_t used, i;
    int k;
    if (v->type == DB_INTEGER) w = wide(0, (unsigned long)v->u.basic.integer & 0xFFFFFFFFUL);
    else {
        for (k = DB_PRECISION / 2 - 1, w = wide(0, 0); k >= 0; k--)
            w = wide_add(wide_mul(w, 100), wide(0, v->u.num.pair[k]));
        if (v->u.num.negative) w = wide_sub(wide(0, 0), w);
    }
    used = 0;
    do {
        unsigned long digit;
        digit = w.lo & ((1UL << bits) - 1);
        buffer[used++] = (char)('0' + digit);
        w = wide((w.hi >> bits), (w.lo >> bits) | ((w.hi << (32 - bits)) & 0xFFFFFFFFUL));
    } while (w.hi || w.lo);
    for (i = 0; i < used; i++) text[i] = buffer[used - 1 - i];
    text[used] = '\0';
    return text_result(s, text, out);
}

/* pg_size_bytes(text): a size as pg_size_pretty writes it ("1.5 kB",
 * "10 MB", "1e3 bytes"), its units powers of 1024, as bytes. */
static db_status_t size_bytes(db_stmt_t *s, const db_text_t *text, size_t offset, db_value_t *out)
{
    static const struct { const char *unit; double factor; } units[] = {
        {"bytes", 1.0}, {"b", 1.0}, {"kb", 1024.0}, {"mb", 1048576.0}, {"gb", 1073741824.0},
        {"tb", 1099511627776.0}, {"pb", 1125899906842624.0}
    };
    char copy[128], unit[16], *end, digits[40], message[220];
    const char *written;
    const char *p;
    double number;
    size_t n, i, u;
    n = text->size < sizeof(copy) - 1 ? text->size : sizeof(copy) - 1;
    memcpy(copy, text->data, n);
    copy[n] = '\0';
    for (p = copy; *p == ' ' || *p == '\t' || *p == '\n'; p++) continue;
    for (i = 0; (p[i] >= '0' && p[i] <= '9') || p[i] == '.' || (!i && (p[i] == '-' || p[i] == '+')); i++) continue;
    if (!i || (i == 1 && (p[0] == '-' || p[0] == '+' || p[0] == '.')) || text->size != n) goto invalid;
    if (p[i] == 'e' || p[i] == 'E') {
        size_t j;
        j = i + 1;
        if (p[j] == '-' || p[j] == '+') j++;
        if (p[j] >= '0' && p[j] <= '9') {
            while (p[j] >= '0' && p[j] <= '9') j++;
            i = j;
        }
    }
    number = strtod(p, &end);
    if (end != p + i) goto invalid;
    for (p = end; *p == ' ' || *p == '\t' || *p == '\n'; p++) continue;
    written = p;
    for (u = 0; *p && *p != ' ' && *p != '\t' && *p != '\n' && u + 1 < sizeof(unit); p++)
        unit[u++] = *p >= 'A' && *p <= 'Z' ? (char)(*p - 'A' + 'a') : *p;
    unit[u] = '\0';
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    if (u) {
        for (i = 0; i < sizeof(units) / sizeof(units[0]) && strcmp(units[i].unit, unit); i++) continue;
        if (i == sizeof(units) / sizeof(units[0]) || *p) {
            sprintf(message, "invalid size: \"%.*s\": Invalid size unit: \"%.*s\". Valid units are \"bytes\", "
                    "\"B\", \"kB\", \"MB\", \"GB\", \"TB\", and \"PB\".", (int)(n < 60 ? n : 60), copy, (int)u,
                    written);
            return db_fail_state(s->db, "22023", DB_RANGE, offset, message);
        }
        number *= units[i].factor;
    }
    if (number >= 9223372036854775808.0 || number < -9223372036854775808.0)
        return db_fail_state(s->db, "22003", DB_RANGE, offset, "bigint out of range");
    /* Rounded half away from zero, as numeric's cast to bigint rounds. */
    sprintf(digits, "%.0f", number < 0 ? -floor(-number + 0.5) : floor(number + 0.5));
    return bigint_result(s->db, digits, offset, out);
invalid:
    sprintf(message, "invalid size: \"%.*s\"", (int)(n < 60 ? n : 60), copy);
    return db_fail_state(s->db, "22023", DB_RANGE, offset, message);
}

/* ---- calls --------------------------------------------------------------- */

db_status_t db_builtin_call(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_t *db;
    db_temporal_t now;
    db_status_t status;
    unsigned char b[16];
    char digits[24];
    size_t i;
    int code;
    db = s->db;
    code = (int)ins->value.u.basic.integer;
    db_value_clear(out);
    if (code == BUILTIN_CLOCK_TIMESTAMP) {
        status = db_read_clock(db, &now);
        if (status != DB_OK) return status;
        *out = db_clock_value(db, DB_TIMESTAMP_TZ, now);
        return DB_OK;
    }
    if (code == BUILTIN_TIMEOFDAY) return time_of_day(s, out);
    if (code == BUILTIN_MERGE_ACTION) {
        static const char *const actions[] = { "UPDATE", "DELETE", "INSERT" };
        if (!s->rare || s->rare->merge_action < MERGE_UPDATE || s->rare->merge_action > MERGE_INSERT) return DB_OK;
        return text_result(s, actions[s->rare->merge_action], out);
    }
    if (code == BUILTIN_UUIDV7) return uuid_v7(s, out);
    if (code == BUILTIN_COLLATION_FOR) return collation_for(s, &args[0], out);
    if (code == BUILTIN_JSONB_SET_LAX) return set_lax(s, ins, args, out);
    /* The rest are strict: NULL for a NULL argument. */
    for (i = 0; i < ins->index; i++) if (args[i].type == DB_NULL) return DB_OK;
    switch (code) {
    case BUILTIN_TO_REGCLASS: case BUILTIN_TO_REGTYPE: case BUILTIN_TO_REGNAMESPACE: case BUILTIN_TO_REGROLE:
    case BUILTIN_TO_REGPROC:
        return to_reg(s, code, &args[0].u.basic.text, out);
    case BUILTIN_CONVERT_FROM: return convert_from(s, &args[0].u.basic.text, &args[1].u.basic.text, ins->offset, out);
    case BUILTIN_CONVERT_TO: return convert_to(s, &args[0].u.basic.text, &args[1].u.basic.text, ins->offset, out);
    case BUILTIN_GET_BYTE: case BUILTIN_SET_BYTE: case BUILTIN_GET_BIT: case BUILTIN_SET_BIT:
        return byte_or_bit(s, code, args, ins->offset, out);
    case BUILTIN_UUID_VERSION: case BUILTIN_UUID_TIMESTAMP: case BUILTIN_UUID_IN: case BUILTIN_UUID_SEND:
        if (!db_uuid_read(&args[0].u.basic.text, b)) return bad_uuid(db, &args[0].u.basic.text, ins->offset);
        if (code == BUILTIN_UUID_TIMESTAMP) return uuid_time(s, b, out);
        if (code == BUILTIN_UUID_SEND) return bytes_result(s, DB_BINARY, (const char *)b, 16, out);
        if (code == BUILTIN_UUID_IN) {
            char text[37];
            db_uuid_write(b, text);
            return text_result(s, text, out);
        }
        if ((b[8] & 0xC0) != 0x80) return DB_OK;
        return integer_result(b[6] >> 4, out);
    case BUILTIN_UNISTR: return unistr(s, &args[0].u.basic.text, ins->offset, out);
    case BUILTIN_INT2SEND: case BUILTIN_INT4SEND: case BUILTIN_INT8SEND:
        return number_send(s, code, &args[0], ins->offset, out);
    case BUILTIN_TO_BIN: case BUILTIN_TO_OCT: return to_base(s, &args[0], code == BUILTIN_TO_BIN ? 1 : 3, out);
    case BUILTIN_SIZE_BYTES: return size_bytes(s, &args[0].u.basic.text, ins->offset, out);
    case BUILTIN_RANDOM_RANGE: return random_range(s, ins, args, out);
    case BUILTIN_SETSEED: {
        /* setseed (seed): random() and the UUIDs from the seed on. */
        char message[120];
        double seed;
        if (!db_is_numeric(args[0].type)) {
            return db_fail_state(db, "42883", DB_TYPE, ins->offset,
                                 "function setseed takes a double precision seed");
        }
        seed = db_to_double(&args[0]);
        if (!(seed >= -1.0 && seed <= 1.0)) {
            sprintf(message, "setseed parameter %.6g is out of allowed range [-1,1]", seed);
            return db_fail_state(db, "22023", DB_RANGE, ins->offset, message);
        }
        db_random_seed(db, seed);
        return text_result(s, "", out);
    }
    case BUILTIN_ARRAY_SHUFFLE: case BUILTIN_ARRAY_SAMPLE:
        return array_draw(s, ins, args, code == BUILTIN_ARRAY_SAMPLE, out);
    case BUILTIN_WIDTH_BUCKET: return bucket_of(s, ins, args, out);
    case BUILTIN_DATE_TRUNC_ZONE: return trunc_zoned(s, ins, args, out);
    case BUILTIN_COLUMN_SIZE: case BUILTIN_COLUMN_SIZE_STORED:
        return db_pg_column_size(s, &args[0], code == BUILTIN_COLUMN_SIZE_STORED, out);
    case BUILTIN_SIZE_PRETTY: return db_pg_size_pretty(s, &args[0], out);
    case BUILTIN_INPUT_IS_VALID: return input_check(s, &args[0].u.basic.text, &args[1].u.basic.text, -1, out);
    case BUILTIN_INPUT_ERROR:
        return input_check(s, &args[0].u.basic.text, &args[1].u.basic.text, args[2].u.basic.integer ? 1 : 0, out);
    case BUILTIN_CRC32C:
        sprintf(digits, "%lu", ds_crc32c(0, args[0].u.basic.text.data, args[0].u.basic.text.size) & 0xFFFFFFFFUL);
        return bigint_result(db, digits, ins->offset, out);
    default: return db_fail(db, DB_ERROR, ins->offset, "unknown built-in function");
    }
}
