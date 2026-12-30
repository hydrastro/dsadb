#include "internal.h"
#include "jsonb.h"
#include <dsa/algorithms/str_algo.h>

/* Count Unicode scalar values. Reject overlong encodings, surrogates,
 * truncated sequences and values beyond U+10FFFF. Embedded NUL is data. */
int db_utf8_length(const db_text_t *text, size_t *count)
{
    const unsigned char *p;
    size_t i, n, length;
    unsigned int lead, k, continuation;
    p = (const unsigned char *)text->data;
    n = text->size;
    /* ASCII, the common case, a byte at a time. */
    for (i = 0; i < n && p[i] < 128; i++) {}
    length = i;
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
int db_unify_types(int *type, int other)
{
    if (other == DB_NULL) return 1;
    if (*type == DB_NULL || *type == DB_UNKNOWN) { *type = other; return 1; }
    if (db_zone_mixed(*type, other)) {
        /* A DATE, TIMESTAMP or TIME beside the type WITH TIME ZONE: that
         * type, the local value read in the session's zone (SQL's
         * comparable datetimes, PostgreSQL's timestamptz and timetz). */
        *type = db_zoneless(*type) == DB_TIME ? DB_TIME_TZ : DB_TIMESTAMP_TZ;
        return 1;
    }
    if (db_comparable_types(*type, other)) {
        if (other > *type) *type = other;
        return 1;
    }
    return other == DB_UNKNOWN || *type == other;
}

/* How far an argument's type is from a parameter's (T341): 0 the same,
 * then wider numbers, then other types an assignment accepts; -1 when an
 * assignment does not. */
static int numeric_rank(int type)
{
    return type == DB_INTEGER ? 1 : type == DB_BIGINT ? 2 : type == DB_DECIMAL ? 3 : 4;
}

static int type_distance(int actual, int formal)
{
    if (actual == DB_NULL || actual == DB_UNKNOWN) return 1;
    if (actual == formal) return 0;
    if (!db_can_assign_type(actual, formal)) return -1;
    if (db_is_numeric(actual) && db_is_numeric(formal))
        return numeric_rank(formal) > numeric_rank(actual) ? 1 + numeric_rank(formal) - numeric_rank(actual) :
                                                             8 + numeric_rank(actual) - numeric_rank(formal);
    return 6;
}

const db_call_t *db_overload(const db_call_t *call, const db_value_t *args)
{
    const db_call_t *c, *best;
    size_t i;
    int score, best_score, d;
    if (!call->first_overload || !call->first_overload->overload) return call;
    best = NULL;
    best_score = 0;
    for (c = call->first_overload; c; c = c->overload) {
        score = 0;
        for (i = 0; i < c->count; i++) {
            d = type_distance((int)args[i].u.basic.integer, (int)c->types[i].type);
            if (d < 0) break;
            score += d;
        }
        if (i < c->count) continue;
        if (!best || score < best_score) {
            best = c;
            best_score = score;
        }
    }
    return best;
}

/* Whether PostgreSQL's EXTRACT has field op for a value of type. */
static int extract_takes(db_op_t op, int type)
{
    int zone, time_field, date_field;
    zone = op == OP_TZ_HOUR || op == OP_TZ_MINUTE || op == OP_TZ_SECONDS;
    time_field = op >= OP_HOUR && op <= OP_EPOCH;
    date_field = (op >= OP_YEAR && op <= OP_ISOYEAR) || op == OP_EPOCH || op == OP_JULIAN;
    switch (type) {
    case DB_DATE: return date_field;
    case DB_TIME: return time_field;
    case DB_TIME_TZ: return time_field || zone;
    case DB_TIMESTAMP: return !zone;
    case DB_TIMESTAMP_TZ: return 1;
    case DB_INTERVAL:
        return op == OP_YEAR || op == OP_MONTH || op == OP_DAY || op == OP_QUARTER || op == OP_DECADE ||
               op == OP_CENTURY || op == OP_MILLENNIUM || time_field;
    case DB_INTERVAL_YM: return op == OP_YEAR || op == OP_MONTH;
    case DB_INTERVAL_DT:
        return op == OP_DAY || op == OP_HOUR || op == OP_MINUTE || op == OP_SECOND || op == OP_EPOCH;
    default: return 0;
    }
}

/* PostgreSQL's error for a field its EXTRACT has not for the type. */
static db_status_t unit_refused(db_t *db, const db_instruction_t *ins, db_op_t op, int type)
{
    static const struct { db_op_t op; const char *name; } units[] = {
        {OP_YEAR, "year"}, {OP_MONTH, "month"}, {OP_DAY, "day"}, {OP_QUARTER, "quarter"}, {OP_DOY, "doy"},
        {OP_ISODOW, "isodow"}, {OP_DOW, "dow"}, {OP_DECADE, "decade"}, {OP_CENTURY, "century"},
        {OP_MILLENNIUM, "millennium"}, {OP_WEEK, "week"}, {OP_ISOYEAR, "isoyear"}, {OP_HOUR, "hour"},
        {OP_MINUTE, "minute"}, {OP_SECOND, "second"}, {OP_MILLISECOND, "milliseconds"},
        {OP_MICROSECOND, "microseconds"}, {OP_EPOCH, "epoch"}, {OP_TZ_HOUR, "timezone_hour"},
        {OP_TZ_MINUTE, "timezone_minute"}, {OP_TZ_SECONDS, "timezone"}, {OP_JULIAN, "julian"}
    };
    char message[120];
    const char *unit, *name;
    size_t i;
    unit = "";
    for (i = 0; i < sizeof(units) / sizeof(units[0]); i++)
        if (units[i].op == op) unit = units[i].name;
    name = type == DB_DATE ? "date" : type == DB_TIME ? "time without time zone" :
           type == DB_TIME_TZ ? "time with time zone" : type == DB_TIMESTAMP ? "timestamp without time zone" :
           type == DB_TIMESTAMP_TZ ? "timestamp with time zone" : "interval";
    sprintf(message, "unit \"%s\" not supported for type %s", unit, name);
    return db_fail_state(db, "0A000", DB_TYPE, ins->offset, message);
}

db_status_t db_scalar_type(db_stmt_t *s, const db_instruction_t *ins,
                           const db_value_t *args, int *out)
{
    db_op_t op;
    size_t i, first;
    int type, test, actual;
    op = ins->op;
    if (ins->value.zone == DB_VARIADIC_LAST && db_variadic_op(op)) {
        /* f(..., VARIADIC array): the array's elements, of any type. */
        actual = (int)args[ins->index - 1].u.basic.integer;
        if (actual != DB_NULL && actual != DB_UNKNOWN && !db_is_collection(actual))
            return db_fail_state(s->db, "42804", DB_TYPE, ins->offset, "VARIADIC argument must be an array");
        if (op == OP_FORMAT || op == OP_CONCAT_WS) {
            actual = (int)args[0].u.basic.integer;
            if (actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        }
        *out = op == OP_JSONB_BUILD_OBJECT || op == OP_JSONB_BUILD_ARRAY ? DB_JSONB : DB_TEXT;
        return DB_OK;
    }
    if (op == OP_COLLATE || op == OP_ENUM) {
        /* COLLATE applies to character strings (11.4, 6.31), and an
         * enumerated type's labels are strings. */
        actual = (int)args[0].u.basic.integer;
        if (actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN)
            return db_fail(s->db, DB_TYPE, ins->offset, op == OP_ENUM ? "an enumerated type compares with strings" :
                           "COLLATE applies to character strings");
        *out = DB_TEXT;
        return DB_OK;
    }
    if (op == OP_JSON_FORMAT || op == OP_JSON_SERIALIZE) {
        actual = (int)args[0].u.basic.integer;
        if (actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN)
            return db_fail(s->db, DB_TYPE, ins->offset, op == OP_JSON_FORMAT ?
                           "FORMAT JSON requires a character string" : "JSON_SERIALIZE requires a character string");
        *out = op == OP_JSON_FORMAT ? DB_JSON_FRAGMENT : ins->value.type;
        return DB_OK;
    }
    if (op == OP_JSON_ARRAY || op == OP_JSON_OBJECT) {
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual == DB_TEXT || actual == DB_NULL || actual == DB_UNKNOWN) continue;
            if (op == OP_JSON_OBJECT && (i % 2) == 0)
                return db_fail(s->db, DB_TYPE, ins->offset, "JSON_OBJECT keys must be character strings");
            if (actual != DB_JSON_FRAGMENT && actual != DB_BOOLEAN && !db_is_numeric(actual))
                return db_fail(s->db, DB_TYPE, ins->offset,
                               op == OP_JSON_OBJECT ? "JSON_OBJECT requires text, Boolean or numeric values" :
                               "JSON_ARRAY requires text, Boolean or numeric items");
        }
        *out = DB_TEXT;
        return DB_OK;
    }
    if (DB_JSONB_OP(op) || DB_JSON_BUILD_OP(op)) return db_jsonb_type(s, ins, args, out);
    if (DB_POPULATE_OP(op)) return db_json_populate_type(s, ins, args, out);
    if (DB_DOC_OP(op)) return db_doc_type(s, ins, args, out);
    if (op >= OP_RECORD && op <= OP_RECORD_NULL) return db_record_type(s, ins, args, out);
    if (DB_JSON_OP(op)) {
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            /* The document may be a JSONB one, read as its text. */
            if (i == 0 && actual == DB_JSONB) continue;
            if (actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN)
                return db_fail(s->db, DB_TYPE, ins->offset, op == OP_IS_JSON ?
                               "IS JSON requires a character string" :
                               "SQL/JSON document and path must be character strings");
        }
        *out = op == OP_JSON_EXISTS || op == OP_IS_JSON ? DB_BOOLEAN : op == OP_JSON_TYPE || op == OP_JSON_SET || op == OP_JSON_REMOVE ? DB_TEXT : ins->value.type;
        if (op == OP_JSON_QUERY && !(ins->value.zone & DB_JSON_TYPED) && (int)args[0].u.basic.integer == DB_JSONB)
            *out = DB_JSONB;
        return DB_OK;
    }
    if (op == OP_GROUPING) { *out = DB_INTEGER; return DB_OK; }
    if (op == OP_DOMAIN) { *out = (int)args[0].u.basic.integer; return DB_OK; }
    if (op == OP_NORMALIZE || op == OP_IS_NORMALIZED) {
        actual = (int)args[0].u.basic.integer;
        if (actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        *out = op == OP_NORMALIZE ? DB_TEXT : DB_BOOLEAN;
        return DB_OK;
    }
    if (op >= OP_MR_COLUMN && op <= OP_MR_AGG) return db_match_type(s, ins, out);
    if (op == OP_NEXTVAL || op == OP_CURRVAL || op == OP_SETVAL) {
        const db_table_t *rel;
        const db_sequence_t *seq;
        rel = ins->value.u.relation;
        seq = rel->sequence ? rel->sequence : rel->identity;
        if (op == OP_SETVAL) {
            actual = (int)args[0].u.basic.integer;
            if (actual != DB_NULL && actual != DB_UNKNOWN && (!db_is_numeric(actual) || actual == DB_DOUBLE))
                goto mismatch;
            if (ins->index > 1) {
                actual = (int)args[1].u.basic.integer;
                if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_BOOLEAN) goto mismatch;
            }
        }
        *out = seq->type;
        return DB_OK;
    }
    if (op == OP_CALL) {
        const db_call_t *call;
        /* Overloads (T341): the one the argument types fit best. */
        call = db_overload(ins->value.u.call, args);
        if (!call) return db_fail(s->db, DB_NOT_FOUND, ins->offset, "no overload of the function takes these arguments");
        ((db_instruction_t *)ins)->value.u.call = (db_call_t *)call;
        for (i = 0; i < call->count; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual != DB_NULL && actual != DB_UNKNOWN && !db_can_assign_type(actual, call->types[i].type))
                return db_fail(s->db, DB_TYPE, ins->offset, "function argument type differs from its parameter");
        }
        *out = call->returns;
        return DB_OK;
    }
    if (op == OP_PERIOD) return db_fail(s->db, DB_SYNTAX, ins->offset, "a PERIOD value needs a period predicate");
    if (op == OP_PERIOD_PREDICATE) {
        /* Datetimes of one kind on both sides; DATE compares with TIMESTAMP. */
        type = DB_NULL;
        for (i = 0; i < ins->index; i++) {
            actual = db_zoneless((int)args[i].u.basic.integer);
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_DATE && actual != DB_TIMESTAMP)
                return db_fail(s->db, DB_TYPE, ins->offset, "a period predicate compares dates or timestamps");
        }
        *out = DB_BOOLEAN;
        return DB_OK;
    }
    if (op == OP_OVERLAPS) {
        int end[2];
        for (i = 0; i < 2; i++) {
            int start, finish;
            start = (int)args[2 * i].u.basic.integer;
            finish = (int)args[2 * i + 1].u.basic.integer;
            if (start != DB_NULL && start != DB_UNKNOWN && !db_is_temporal(start)) goto mismatch;
            end[i] = db_is_any_interval(finish) ? db_interval_arithmetic_type(OP_ADD, start, finish) : finish;
            if (end[i] < 0 || (end[i] != DB_NULL && end[i] != DB_UNKNOWN && !db_is_temporal(end[i]))) goto mismatch;
            type = start;
            if (!db_unify_types(&type, end[i])) goto mismatch;
        }
        type = (int)args[0].u.basic.integer;
        if (!db_unify_types(&type, (int)args[2].u.basic.integer) || !db_unify_types(&type, end[0]) ||
            !db_unify_types(&type, end[1])) goto mismatch;
        *out = DB_BOOLEAN;
        return DB_OK;
    }
    if (op == OP_SUBQUERY) {
        db_derived_t *d;
        d = ins->value.u.query;
        db_correlate_types(d, args + (ins->index - d->correlated));
        *out = DB_BOOLEAN;
        if (d->kind == SOURCE_EXISTS || d->kind == SOURCE_UNIQUE) return DB_OK;
        type = ((db_column_t *)ds_vec_at(&d->table->columns, d->field))->type;
        if (d->kind == SOURCE_ARRAY || d->kind == SOURCE_MULTISET) {
            if (db_is_collection(type))
                return db_fail(s->db, DB_TYPE, ins->offset, "a collection's elements cannot be collections");
            if (type == DB_RECORD)
                return db_fail_state(s->db, "0A000", DB_UNSUPPORTED, ins->offset,
                                     "arrays of composite types are not supported");
            *out = (d->kind == SOURCE_ARRAY ? DB_ARRAY : DB_MULTISET) + (type == DB_UNKNOWN ? DB_NULL : type);
            return DB_OK;
        }
        if (d->kind == SOURCE_SCALAR && !d->row_width) *out = type;
        else if (d->row_width) {
            for (i = 0; i < d->row_width; i++) {
                type = ((db_column_t *)ds_vec_at(&d->table->columns, i))->type;
                if (!db_unify_types(&type, (int)args[i].u.basic.integer)) goto mismatch;
            }
        } else if (!db_unify_types(&type, (int)args->u.basic.integer)) goto mismatch;
        return DB_OK;
    }
    type = test = DB_NULL;
    first = op == OP_SIMPLE_CASE ? 1 : 0;
    if ((op == OP_SHIFT_LEFT || op == OP_SHIFT_RIGHT) && ins->index == 2 &&
        ((int)args[0].u.basic.integer == DB_TEXT || (int)args[1].u.basic.integer == DB_TEXT) &&
        !db_is_numeric((int)args[0].u.basic.integer) && !db_is_numeric((int)args[1].u.basic.integer)) {
        /* Network addresses' text (inet.c): << and >>, contained by and
         * containing. */
        *out = DB_BOOLEAN;
        return DB_OK;
    }
    if (op == OP_BIT_COUNT && ins->index == 1 && (int)args[0].u.basic.integer == DB_BINARY) {
        /* PostgreSQL's bit_count(bytea): its bits set, a BIGINT. */
        *out = DB_BIGINT;
        return DB_OK;
    }
    if (op >= OP_BITAND && op <= OP_BIT_COUNT) {
        type = DB_INTEGER;
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            /* A shift is as wide as what it shifts. */
            if (actual == DB_BIGINT && (i == 0 || (op != OP_SHIFT_LEFT && op != OP_SHIFT_RIGHT))) type = DB_BIGINT;
            else if (actual != DB_INTEGER && actual != DB_BIGINT && actual != DB_NULL && actual != DB_UNKNOWN)
                goto mismatch;
        }
        *out = op == OP_BIT_COUNT ? DB_INTEGER : type;
        return DB_OK;
    }
    if (op >= OP_ROW_ANY && op <= OP_ROW_BETWEEN_SYMMETRIC) {
        size_t col, width;
        width = ins->value.u.row_test.width;
        for (col = 0; col < width; col++) {
            type = (int)args[col].u.basic.integer;
            for (i = col + width; i < ins->index; i += width)
                if (!db_unify_types(&type, (int)args[i].u.basic.integer)) goto mismatch;
        }
        *out = DB_BOOLEAN;
        return DB_OK;
    }
    if (op == OP_ROW_COMPARE) {
        for (i=0;i<ins->index/2;i++) {
            type=(int)args[i].u.basic.integer;
            if (!db_unify_types(&type,(int)args[i+ins->index/2].u.basic.integer)) goto mismatch;
        }
        *out=DB_BOOLEAN;
        return DB_OK;
    }
    if (op >= OP_SQLITE_DATE && op <= OP_SQLITE_STRFTIME) {
        /* SQLite's: any time value and modifiers. date(x) and time(x) of
         * a datetime are MySQL's DATE() and TIME(): its date or time. */
        actual = ins->index ? (int)args[0].u.basic.integer : DB_NULL;
        if (ins->index == 1 && (op == OP_SQLITE_DATE || op == OP_SQLITE_TIME) &&
            (actual == DB_DATE || db_zoneless(actual) == DB_TIMESTAMP ||
             (op == OP_SQLITE_TIME && db_zoneless(actual) == DB_TIME))) {
            *out = op == OP_SQLITE_DATE ? DB_DATE : DB_TIME;
            return DB_OK;
        }
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (db_is_collection(actual) || actual == DB_PAIR) goto mismatch;
        }
        *out = op == OP_SQLITE_JULIANDAY ? DB_DOUBLE :
               op == OP_SQLITE_UNIXEPOCH ? (ins->value.u.basic.integer ? DB_DOUBLE : DB_BIGINT) : DB_TEXT;
        return DB_OK;
    }
    if (op == OP_JUSTIFY_HOURS || op == OP_JUSTIFY_DAYS || op == OP_JUSTIFY_INTERVAL) {
        actual = (int)args->u.basic.integer;
        if (actual != DB_NULL && actual != DB_UNKNOWN && !db_is_any_interval(actual)) goto mismatch;
        *out = DB_INTERVAL;
        return DB_OK;
    }
    if (op == OP_AGE) {
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_DATE && db_zoneless(actual) != DB_TIMESTAMP)
                goto mismatch;
        }
        *out = DB_INTERVAL;
        return DB_OK;
    }
    if (op == OP_MAKE_INTERVAL) {
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_INTEGER && actual != DB_BIGINT &&
                (i < 6 || !db_is_numeric(actual)))
                goto mismatch;
        }
        *out = DB_INTERVAL;
        return DB_OK;
    }
    if (op == OP_LAST_DAY || op == OP_DAYS_IN_MONTH || op == OP_LEAP_YEAR) {
        actual = db_zoneless((int)args->u.basic.integer);
        if (actual != DB_DATE && actual != DB_TIMESTAMP && actual != DB_NULL && actual != DB_UNKNOWN)
            goto mismatch;
        *out = op == OP_LAST_DAY ? DB_DATE : op == OP_LEAP_YEAR ? DB_BOOLEAN : DB_INTEGER;
        return DB_OK;
    }
    if (op == OP_TO_HEX) {
        actual = (int)args[0].u.basic.integer;
        if (actual != DB_INTEGER && actual != DB_BIGINT && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        *out = DB_TEXT;
        return DB_OK;
    }
    if (op == OP_DATE_BIN || op == OP_TIME_BUCKET) {
        /* A width (an interval, its text, or for TIME_BUCKET an integer),
         * then datetimes (or their text); TIME_BUCKET of integers gives
         * integers, and of a date a date. DATE_BIN of a date is a
         * timestamp, as in PostgreSQL. */
        int width, source, origin, integral;
        width = (int)args[0].u.basic.integer;
        source = (int)args[1].u.basic.integer;
        origin = ins->index > 2 ? (int)args[2].u.basic.integer : DB_NULL;
        integral = op == OP_TIME_BUCKET && (width == DB_INTEGER || width == DB_BIGINT || source == DB_INTEGER ||
                                            source == DB_BIGINT);
        if (integral) {
            if ((width != DB_INTEGER && width != DB_BIGINT && width != DB_NULL && width != DB_UNKNOWN) ||
                (source != DB_INTEGER && source != DB_BIGINT && source != DB_NULL && source != DB_UNKNOWN) ||
                (origin != DB_INTEGER && origin != DB_BIGINT && origin != DB_NULL && origin != DB_UNKNOWN))
                goto mismatch;
            *out = source == DB_INTEGER || source == DB_BIGINT ? source : width == DB_BIGINT ? DB_BIGINT : DB_INTEGER;
            return DB_OK;
        }
        if (!db_is_any_interval(width) && width != DB_TEXT && width != DB_NULL && width != DB_UNKNOWN) goto mismatch;
        for (i = 1; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual != DB_TIMESTAMP && actual != DB_TIMESTAMP_TZ && actual != DB_DATE && actual != DB_TEXT &&
                actual != DB_NULL && actual != DB_UNKNOWN)
                goto mismatch;
        }
        if (source == DB_TIMESTAMP || source == DB_TIMESTAMP_TZ) *out = source;
        else if (source == DB_DATE) *out = op == OP_TIME_BUCKET ? DB_DATE : DB_TIMESTAMP;
        else *out = origin == DB_TIMESTAMP_TZ ? DB_TIMESTAMP_TZ : DB_TIMESTAMP;
        return DB_OK;
    }
    if (op == OP_ADD_MONTHS || op == OP_MONTHS_BETWEEN || op == OP_DATEDIFF) {
        for (i = 0; i < 2; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual == DB_NULL || actual == DB_UNKNOWN) continue;
            if (op == OP_ADD_MONTHS && i == 1) {
                if (actual != DB_INTEGER) goto mismatch;
            } else if (actual != DB_DATE && db_zoneless(actual) != DB_TIMESTAMP) goto mismatch;
        }
        actual = (int)args[0].u.basic.integer;
        *out = op == OP_MONTHS_BETWEEN ? DB_DOUBLE : op == OP_DATEDIFF ? DB_BIGINT :
               db_zoneless(actual) == DB_TIMESTAMP ? actual : DB_DATE;
        return DB_OK;
    }
    if (op >= OP_TO_CHAR && op <= OP_TO_NUMBER) {
        actual = (int)args[0].u.basic.integer;
        type = (int)args[1].u.basic.integer;
        if (type != DB_TEXT && type != DB_NULL && type != DB_UNKNOWN) goto mismatch;
        if (op == OP_TO_CHAR ? !db_is_temporal(actual) && !db_is_any_interval(actual) && !db_is_numeric(actual) &&
                               actual != DB_NULL &&
                               actual != DB_UNKNOWN
                             : actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN)
            goto mismatch;
        *out = op == OP_TO_CHAR ? DB_TEXT : op == OP_TO_DATE ? DB_DATE : op == OP_TO_TIMESTAMP ? DB_TIMESTAMP :
               DB_DECIMAL;
        return DB_OK;
    }
    if (op == OP_ANY_ARRAY || op == OP_ALL_ARRAY) {
        actual = (int)args[1].u.basic.integer;
        type = (int)args[0].u.basic.integer;
        /* A number against text: PostgreSQL's int2vector or oidvector
         * ("1 2"), as the catalogs here keep pg_index.indkey. */
        if (actual == DB_TEXT && (db_is_numeric(type) || type == DB_NULL || type == DB_UNKNOWN)) {
            *out = DB_BOOLEAN;
            return DB_OK;
        }
        if (actual != DB_NULL && actual != DB_UNKNOWN && !db_is_collection(actual)) goto mismatch;
        *out = DB_BOOLEAN;
        return DB_OK;
    }
    if (op == OP_PG_CATALOG) {
        *out = db_pg_function_type((int)ins->value.u.basic.integer);
        return DB_OK;
    }
    if (op == OP_ADVISORY) {
        *out = db_advisory_type((int)ins->value.u.basic.integer);
        return DB_OK;
    }
    if (op == OP_CQL)
        return db_cql_function_type(s->db, (int)ins->value.u.basic.integer, args, ins->index, ins->offset, out);
    if (op == OP_CONTRIB)
        return db_contrib_type(s->db, (int)ins->value.u.basic.integer, args, ins->index, ins->offset, out);
    if (op == OP_CURRENT_SETTING) {
        actual = (int)args[0].u.basic.integer;
        if (actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        if (ins->index == 2) {
            actual = (int)args[1].u.basic.integer;
            if (actual != DB_BOOLEAN && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        }
        *out = DB_TEXT;
        return DB_OK;
    }
    if (op == OP_SET_CONFIG) {
        /* pg_dump's set_config('search_path', '', false): names here are
         * qualified anyway, so the setting changes nothing; its value.
         * An engine setting changes (settings.c). */
        for (i = 0; i < 2; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        }
        *out = DB_TEXT;
        return DB_OK;
    }
    if (op == OP_RANDOM || op == OP_UUID || op == OP_MD5 || op == OP_SHA256 || op == OP_SHA1 || op == OP_CRC32) {
        if (op != OP_RANDOM && op != OP_UUID) {
            actual = (int)args->u.basic.integer;
            if (actual != DB_TEXT && actual != DB_BINARY && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        }
        *out = op == OP_RANDOM ? DB_DOUBLE : op == OP_SHA256 ? DB_BINARY : op == OP_CRC32 ? DB_BIGINT : DB_TEXT;
        return DB_OK;
    }
    if ((op >= OP_SQRT && op <= OP_PI) || op == OP_PAIR) {
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (!db_is_numeric(actual) && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        }
        *out = op == OP_PAIR ? DB_PAIR : DB_DOUBLE;
        /* PostgreSQL's numeric sqrt, exp, ln and log: of a DECIMAL a
         * DECIMAL (|/ is DOUBLE PRECISION's alone), and log(b, x) of
         * exact numbers, its only form. */
        if ((op == OP_SQRT || op == OP_EXP || op == OP_LN || op == OP_LOG10 || op == OP_LOG) &&
            ins->value.type != DB_DOUBLE) {
            type = (int)args[0].u.basic.integer;
            actual = ins->index == 2 ? (int)args[1].u.basic.integer : type;
            if (ins->index == 1 ? type == DB_DECIMAL : type != DB_DOUBLE && actual != DB_DOUBLE)
                *out = DB_DECIMAL;
        }
        return DB_OK;
    }
    if (op == OP_POWER) {
        type = (int)args[0].u.basic.integer;
        actual = (int)args[1].u.basic.integer;
        if ((!db_is_numeric(type) && type != DB_NULL && type != DB_UNKNOWN) ||
            (!db_is_numeric(actual) && actual != DB_NULL && actual != DB_UNKNOWN)) goto mismatch;
        /* As PostgreSQL resolves power and ^: a DECIMAL where one meets
         * no DOUBLE, else a DOUBLE, integers' powers included. */
        *out = (type == DB_DECIMAL || actual == DB_DECIMAL) && type != DB_DOUBLE && actual != DB_DOUBLE ?
               DB_DECIMAL : DB_DOUBLE;
        return DB_OK;
    }
    if (op >= OP_GCD && op <= OP_FACTORIAL) {
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual != DB_INTEGER && actual != DB_UNKNOWN && actual != DB_NULL) goto mismatch;
        }
        *out = DB_INTEGER;
        return DB_OK;
    }
    if (op == OP_TIMESTAMPADD || op == OP_TIMESTAMPDIFF) {
        for (i=0; i<2; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual == DB_NULL || actual == DB_UNKNOWN) continue;
            if (op == OP_TIMESTAMPADD && i == 0) {
                if (actual != DB_INTEGER) goto mismatch;
            } else if (actual != DB_DATE && db_zoneless(actual) != DB_TIMESTAMP) goto mismatch;
        }
        *out = op == OP_TIMESTAMPDIFF ? DB_BIGINT : (int)args[1].u.basic.integer == DB_TIMESTAMP_TZ ? DB_TIMESTAMP_TZ :
               ins->value.u.basic.integer > UNIT_DAY ? DB_TIMESTAMP : (int)args[1].u.basic.integer;
        return DB_OK;
    }
    if ((op >= OP_YEAR && op <= OP_EPOCH) || op == OP_TZ_HOUR || op == OP_TZ_MINUTE || op == OP_TZ_SECONDS ||
        op == OP_JULIAN) {
        /* EXTRACT's fields, each of the types PostgreSQL has it for
         * (0A000 for the others): of a value WITH TIME ZONE, those of
         * its local time; date_part's (value set) reads a date as a
         * timestamp. */
        actual = (int)args[0].u.basic.integer;
        if (actual == DB_DATE && ins->value.u.basic.integer) actual = DB_TIMESTAMP;
        if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_INTERVAL && !db_is_interval(actual) &&
            !db_is_temporal(actual))
            goto mismatch;
        if (actual != DB_NULL && actual != DB_UNKNOWN && !extract_takes(op, actual))
            return unit_refused(s->db, ins, op, actual);
        *out = op == OP_SECOND || op == OP_EPOCH || op == OP_JULIAN ||
               (op == OP_MILLISECOND && !db_is_interval(actual)) ? DB_DECIMAL : DB_INTEGER;
        return DB_OK;
    }
    if (op == OP_AT_ZONE) {
        /* datetime AT TIME ZONE interval or text, AT LOCAL: WITH TIME ZONE. */
        actual = (int)args[0].u.basic.integer;
        if (actual != DB_NULL && actual != DB_UNKNOWN && !db_is_temporal(actual)) goto mismatch;
        if (ins->index == 2) {
            type = (int)args[1].u.basic.integer;
            if (type != DB_NULL && type != DB_UNKNOWN && type != DB_INTERVAL_DT && type != DB_INTERVAL &&
                type != DB_TEXT)
                goto mismatch;
        }
        if (db_zoneless(actual) == DB_TIME) *out = DB_TIME_TZ;
        else if (ins->value.u.basic.integer)
            /* PostgreSQL's: WITH TIME ZONE (or a value of no known type, as
             * its timestamptz) to the local time; a local one to the instant. */
            *out = actual == DB_TIMESTAMP || actual == DB_DATE ? DB_TIMESTAMP_TZ : DB_TIMESTAMP;
        else *out = DB_TIMESTAMP_TZ;
        return DB_OK;
    }
    if ((op == OP_MAKE_TIMESTAMP && ins->index != 2) || op == OP_MAKE_TIMESTAMPTZ) {
        /* PostgreSQL's MAKE_TIMESTAMP and MAKE_TIMESTAMPTZ (year, month,
         * day, hour, min, sec [, zone]): the seconds may have a fraction. */
        if (ins->index != 6 && !(op == OP_MAKE_TIMESTAMPTZ && ins->index == 7))
            return db_fail(s->db, DB_SYNTAX, ins->offset, "wrong scalar function argument count");
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual == DB_NULL || actual == DB_UNKNOWN) continue;
            if (i == 6 ? actual != DB_TEXT : i == 5 ? !db_is_numeric(actual) :
                actual != DB_INTEGER && actual != DB_BIGINT)
                goto mismatch;
        }
        *out = op == OP_MAKE_TIMESTAMP ? DB_TIMESTAMP : DB_TIMESTAMP_TZ;
        return DB_OK;
    }
    if (op == OP_MAKE_DATE || op == OP_MAKE_TIME || op == OP_MAKE_TIMESTAMP || op == OP_DATE_TRUNC) {
        for (i=0; i<ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual == DB_NULL || actual == DB_UNKNOWN) continue;
            if (op == OP_DATE_TRUNC && i == 1) {
                if (!db_is_temporal(actual) && actual != DB_INTERVAL) goto mismatch;
            } else {
                type = op == OP_MAKE_TIMESTAMP ? (i ? DB_TIME : DB_DATE) :
                       op == OP_DATE_TRUNC ? DB_TEXT : DB_INTEGER;
                /* PostgreSQL's MAKE_TIME seconds may have a fraction. */
                if (op == OP_MAKE_TIME && i == 2 && ins->index == 3 && db_is_numeric(actual)) continue;
                if (actual != type) goto mismatch;
            }
        }
        /* date_trunc of a date is PostgreSQL's: a timestamptz. */
        *out = op == OP_DATE_TRUNC ? ((int)args[1].u.basic.integer == DB_DATE ? DB_TIMESTAMP_TZ :
                                      (int)args[1].u.basic.integer) :
               op == OP_MAKE_DATE ? DB_DATE : op == OP_MAKE_TIME ? DB_TIME : DB_TIMESTAMP;
        return DB_OK;
    }
    if (op == OP_TRUNC && db_is_temporal((int)args[0].u.basic.integer)) {
        /* Oracle's TRUNC (datetime[, format]). */
        if (ins->index == 2) {
            actual = (int)args[1].u.basic.integer;
            if (actual != DB_TEXT && actual != DB_UNKNOWN && actual != DB_NULL) goto mismatch;
        }
        *out = (int)args[0].u.basic.integer;
        return DB_OK;
    }
    if (op == OP_RAISE_ERROR) {
        /* No value of its own: NULL, which a CASE takes the type of the
         * other branches for. */
        for (i = 0; i < 2; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        }
        *out = DB_NULL;
        return DB_OK;
    }
    if (op == OP_MYSQL_DATE_ADD) {
        /* MySQL's DATE_ADD with days or longer: a DATE stays a DATE. */
        int result;
        result = db_interval_arithmetic_type(ins->value.u.basic.integer ? OP_SUB : OP_ADD,
                                             (int)args[0].u.basic.integer, (int)args[1].u.basic.integer);
        if (result < 0) goto mismatch;
        *out = (int)args[0].u.basic.integer == DB_DATE && result == DB_TIMESTAMP ? DB_DATE : result;
        return DB_OK;
    }
    if (op == OP_MYSQL_WEEK || op == OP_MYSQL_YEARWEEK || op == OP_DATEPART || op == OP_DATENAME) {
        /* MySQL's WEEK and YEARWEEK (date[, mode]); SQL Server's DATEPART and DATENAME. */
        actual = (int)args[0].u.basic.integer;
        if (actual != DB_NULL && actual != DB_UNKNOWN && !db_is_temporal(actual)) goto mismatch;
        if (ins->index == 2) {
            actual = (int)args[1].u.basic.integer;
            if (actual != DB_INTEGER && actual != DB_UNKNOWN && actual != DB_NULL) goto mismatch;
        }
        *out = op == OP_DATENAME ? DB_TEXT : DB_INTEGER;
        return DB_OK;
    }
    if (op == OP_ROUND || op == OP_TRUNC || op == OP_FLOOR || op == OP_CEIL) {
        type = (int)args[0].u.basic.integer;
        if (!db_is_numeric(type) && type != DB_UNKNOWN && type != DB_NULL) goto mismatch;
        if (ins->index == 2) {
            actual = (int)args[1].u.basic.integer;
            if (actual != DB_INTEGER && actual != DB_UNKNOWN && actual != DB_NULL) goto mismatch;
            /* Places make an exact number PostgreSQL's numeric. */
            *out = type == DB_DOUBLE ? DB_DOUBLE : DB_DECIMAL;
            return DB_OK;
        }
        *out = type;
        return DB_OK;
    }
    if (op == OP_TYPEOF || op == OP_PG_TYPEOF) { *out=DB_TEXT; return DB_OK; }
    if (op == OP_SCALE || op == OP_MIN_SCALE || op == OP_TRIM_SCALE) {
        actual = (int)args[0].u.basic.integer;
        if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_INTEGER && actual != DB_BIGINT &&
            actual != DB_DECIMAL) goto mismatch;
        *out = op == OP_TRIM_SCALE ? DB_DECIMAL : DB_INTEGER;
        return DB_OK;
    }
    if (op == OP_SAMPLE) {
        actual = (int)args[1].u.basic.integer;
        if (!db_is_numeric(actual) && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        actual = (int)args[2].u.basic.integer;
        if (actual != DB_INTEGER && actual != DB_BIGINT && actual != DB_NULL && actual != DB_UNKNOWN)
            goto mismatch;
        *out = DB_BOOLEAN;
        return DB_OK;
    }
    if (op >= OP_REGEXP_MATCH && op <= OP_REGEXP_NTH) {
        /* (n,) subject, pattern [, options]: n an INTEGER, the rest text. */
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            type = op == OP_REGEXP_NTH && i == 0 ? DB_INTEGER : DB_TEXT;
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != type) goto mismatch;
        }
        *out = op == OP_REGEXP_MATCHES ? DB_INTEGER : (int)DB_ARRAY + DB_TEXT;
        return DB_OK;
    }
    if (op >= OP_LIKE_REGEX && op <= OP_TRANSLATE_REGEX) {
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            type = i < 3 || (op == OP_TRANSLATE_REGEX && i == 3) ? DB_TEXT : DB_INTEGER;
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != type) goto mismatch;
        }
        *out = op == OP_LIKE_REGEX ? DB_BOOLEAN :
               op == OP_OCCURRENCES_REGEX || op == OP_POSITION_REGEX ? DB_INTEGER : DB_TEXT;
        return DB_OK;
    }
    if (op == OP_ASCII || op == OP_CHR) {
        actual = (int)args[0].u.basic.integer;
        if (actual != DB_NULL && actual != DB_UNKNOWN && actual != (op == OP_ASCII ? DB_TEXT : DB_INTEGER))
            goto mismatch;
        *out = op == OP_ASCII ? DB_INTEGER : DB_TEXT;
        return DB_OK;
    }
    if (op == OP_ENCODE || op == OP_DECODE) {
        /* ENCODE(binary, 'hex' | 'base64') is text; DECODE(text, format) binary. */
        for (i = 0; i < 2; i++) {
            actual = (int)args[i].u.basic.integer;
            type = !i && op == OP_ENCODE ? DB_BINARY : DB_TEXT;
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != type) goto mismatch;
        }
        *out = op == OP_ENCODE ? DB_TEXT : DB_BINARY;
        return DB_OK;
    }
    if (op == OP_WIDTH_BUCKET) {
        for (i = 0; i < 4; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual == DB_NULL || actual == DB_UNKNOWN) continue;
            if (i == 3 ? actual != DB_INTEGER : !db_is_numeric(actual)) goto mismatch;
        }
        *out = DB_INTEGER;
        return DB_OK;
    }
    if (op >= OP_ARRAY && op <= OP_ARRAY_ASSIGN) return db_collection_type(s, ins, args, out);
    if (op >= OP_L2_DISTANCE && op <= OP_L2_NORMALIZE) return db_vector_type(s, ins, args, out);
    if (op >= OP_TO_TSVECTOR && op <= OP_MATCH_AGAINST) return db_fts_type(s, ins, args, out);
    if (op >= OP_ST_GEOMFROMTEXT && op <= OP_MBR_EQUALS) return db_spatial_type(s, ins, args, out);
    if (op == OP_PIPE && (ins->value.u.basic.integer == DB_PIPE_APPEND ||
                          ins->value.u.basic.integer == DB_PIPE_PREPEND)) {
        /* PostgreSQL's array || element and element || array. */
        int append;
        append = ins->value.u.basic.integer == DB_PIPE_APPEND;
        if (!db_collection_element_concat_type((int)args[append ? 0 : 1].u.basic.integer,
                                               (int)args[append ? 1 : 0].u.basic.integer, out))
            return db_fail(s->db, DB_TYPE, ins->offset, "|| joins an array and an element of its type");
        return DB_OK;
    }
    if (op == OP_PIPE && (db_is_collection((int)args[0].u.basic.integer) ||
                          db_is_collection((int)args[1].u.basic.integer))) {
        /* Array concatenation (6.37). */
        if (!db_collection_concat_type((int)args[0].u.basic.integer, (int)args[1].u.basic.integer, out))
            return db_fail(s->db, DB_TYPE, ins->offset, "|| concatenates two arrays of one element type");
        return DB_OK;
    }
    if (op == OP_PIPE || op == OP_CONCAT || op == OP_OVERLAY || op == OP_HEX) {
        /* Binary strings concatenate, overlay and print as hex (6.31). */
        int binary;
        binary = 0;
        for (i = 0; i < ins->index && !(op == OP_OVERLAY && i >= 2); i++)
            if ((int)args[i].u.basic.integer == DB_BINARY) binary = 1;
        if (binary) {
            for (i = 0; i < ins->index; i++) {
                actual = (int)args[i].u.basic.integer;
                type = op == OP_OVERLAY && i >= 2 ? DB_INTEGER : DB_BINARY;
                if (actual != DB_NULL && actual != DB_UNKNOWN && actual != type) goto mismatch;
            }
            *out = op == OP_HEX ? DB_TEXT : DB_BINARY;
            return DB_OK;
        }
    }
    if (op == OP_PIPE && ((int)args[0].u.basic.integer == DB_TEXT) != ((int)args[1].u.basic.integer == DB_TEXT)) {
        /* PostgreSQL's text || value: the other side as CAST (x AS TEXT). */
        actual = (int)args[(int)args[0].u.basic.integer == DB_TEXT ? 1 : 0].u.basic.integer;
        if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_BINARY && !db_is_collection(actual) &&
            actual != DB_PAIR) {
            *out = DB_TEXT;
            return DB_OK;
        }
    }
    if (op == OP_FORMAT && (ins->index == 2 || ins->index == 3) &&
        (db_is_temporal((int)args[0].u.basic.integer) || db_is_numeric((int)args[0].u.basic.integer))) {
        /* SQL Server's FORMAT (value, format[, culture]). */
        for (i = 1; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
        }
        *out = DB_TEXT;
        return DB_OK;
    }
    if (op == OP_FORMAT) {
        /* format(text, ...): a format string, then values of any type. */
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (!i && actual != DB_TEXT && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
            if (actual == DB_PAIR) goto mismatch;
        }
        *out = DB_TEXT;
        return DB_OK;
    }
    if (op == OP_CONCAT || op == OP_CONCAT_WS) {
        /* CONCAT and CONCAT_WS take any values, as CAST (x AS TEXT) writes
         * them (an array as PostgreSQL prints it); NULLs are left out. */
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if ((db_is_collection(actual) && op == OP_CONCAT_WS && !i) || actual == DB_PAIR) goto mismatch;
        }
        *out = DB_TEXT;
        return DB_OK;
    }
    if (op >= OP_CONCAT && op <= OP_OVERLAY) {
        for (i=0;i<ins->index;i++) {
            actual = (int)args[i].u.basic.integer;
            type = (((op == OP_REPEAT || op==OP_LPAD || op==OP_RPAD) && i==1) ||
                    (op==OP_SPLIT_PART && i==2) || (op==OP_OVERLAY && i>=2)) ? DB_INTEGER : DB_TEXT;
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != type) goto mismatch;
        }
        *out = DB_TEXT;
        return DB_OK;
    }
    if (op == OP_CAST || op == OP_TRY_CAST) {
        actual = (int)args[0].u.basic.integer;
        if (db_is_collection(actual) && ins->value.type == DB_TEXT) {
            /* A collection to text: PostgreSQL's array text ({1,2}). */
            *out = DB_TEXT;
            return DB_OK;
        }
        if (db_is_collection(ins->value.type) || db_is_collection(actual)) {
            /* A collection casts to a collection of its kind, element by
             * element (6.13). */
            if (actual != DB_NULL && actual != DB_UNKNOWN &&
                !(actual == DB_TEXT && db_is_collection(ins->value.type)) &&
                (!db_is_collection(ins->value.type) || !db_is_collection(actual) ||
                 db_is_array(actual) != db_is_array(ins->value.type)))
                goto mismatch;
            *out = ins->value.type;
            return DB_OK;
        }
        if (ins->value.type == DB_TEXT) { *out = DB_TEXT; return DB_OK; }
        if (ins->value.type == DB_JSONB || actual == DB_JSONB) {
            /* Documents from text (parsed) and from documents; to text above. */
            if (ins->value.type != DB_JSONB ||
                (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_TEXT && actual != DB_JSONB))
                goto mismatch;
            *out = DB_JSONB;
            return DB_OK;
        }
        if (ins->value.type == DB_BINARY || actual == DB_BINARY) {
            /* Binary strings cast to binary strings and, as UTF-8, to and from text. */
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_TEXT && actual != DB_BINARY)
                goto mismatch;
            if (ins->value.type != DB_BINARY) goto mismatch;
            *out = DB_BINARY;
            return DB_OK;
        }
        if (ins->value.type == DB_INTERVAL || actual == DB_INTERVAL) {
            /* PostgreSQL's interval: from text, any interval or (with a
             * single field) a number; to an interval class, or a TIME (its
             * time of day, as PostgreSQL's interval::time). */
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_TEXT && !db_is_any_interval(actual) &&
                !(ins->value.type == DB_INTERVAL && db_is_numeric(actual) && ins->value.u.cast.precision &&
                  DB_QUALIFIER_START(ins->value.u.cast.precision) == DB_QUALIFIER_END(ins->value.u.cast.precision)))
                goto mismatch;
            if (ins->value.type != DB_INTERVAL && !db_is_interval(ins->value.type) && ins->value.type != DB_TIME)
                goto mismatch;
            *out = ins->value.type;
            return DB_OK;
        }
        if (db_is_interval(ins->value.type) || db_is_interval(actual)) {
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_TEXT && actual != (int)ins->value.type &&
                !(db_is_interval(ins->value.type) && db_is_numeric(actual)))
                goto mismatch;
            *out = ins->value.type;
            return DB_OK;
        }
        if (ins->value.type==DB_BOOLEAN) {
            if (actual!=DB_BOOLEAN && actual!=DB_TEXT && actual!=DB_INTEGER &&
                actual!=DB_UNKNOWN && actual!=DB_NULL) goto mismatch;
        } else if (actual == DB_BOOLEAN) {
            /* PostgreSQL's boolean::integer, 1 or 0. */
            if (ins->value.type != DB_INTEGER && ins->value.type != DB_BIGINT) goto mismatch;
        } else if (db_is_temporal(ins->value.type)) {
            /* Text, a timestamp (with or without a zone) to any datetime,
             * a type to itself with or without a zone, a date to a timestamp. */
            if (actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_TEXT &&
                db_zoneless(actual) != db_zoneless((int)ins->value.type) && db_zoneless(actual) != DB_TIMESTAMP &&
                !(actual == DB_DATE && db_zoneless((int)ins->value.type) == DB_TIMESTAMP)) goto mismatch;
        } else if (!db_is_numeric(actual) && actual != DB_NULL && actual != DB_UNKNOWN && actual != DB_TEXT)
            goto mismatch;
        *out = ins->value.type;
        return DB_OK;
    }
    if (op == OP_SUBSTRING_SIMILAR) {
        for (i = 0; i < ins->index; i++) {
            actual = (int)args[i].u.basic.integer;
            if (actual != DB_TEXT && actual != DB_UNKNOWN && actual != DB_NULL) goto mismatch;
        }
        *out = DB_TEXT;
        return DB_OK;
    }
    if (op == OP_SUBSTRING || op == OP_LEFT || op == OP_RIGHT) {
        int string;
        string = (int)args[0].u.basic.integer == DB_BINARY ? DB_BINARY : DB_TEXT;
        for (i = 0; i < ins->index; i++) {
            type = i ? DB_INTEGER : string;
            actual = (int)args[i].u.basic.integer;
            if (actual != type && actual != DB_UNKNOWN && actual != DB_NULL) goto mismatch;
        }
        *out = string;
        return DB_OK;
    }
    for (i = 0; i < ins->index; i++) {
        actual = (int)args[i].u.basic.integer;
        if (op == OP_EXTENDED_CASE) {
            /* The operand, then predicate and result pairs, then ELSE. */
            if (!i) continue;
            if (i != ins->index - 1 && i % 2) {
                if (actual != DB_BOOLEAN && actual != DB_NULL && actual != DB_UNKNOWN) goto mismatch;
                continue;
            }
        }
        if (op == OP_CASE || op == OP_SIMPLE_CASE) {
            if (i < first || (i != ins->index - 1 && (i - first) % 2 == 0)) {
                if (op == OP_CASE) test = DB_BOOLEAN;
                if (!db_unify_types(&test, actual)) goto mismatch;
                continue;
            }
        }
        if (!db_unify_types(&type, actual)) goto mismatch;
    }
    if (op == OP_ABS && db_is_interval(type)) {
        *out = type;                       /* ABS of an interval (6.30). */
    } else if (op == OP_ABS || op == OP_SIGN || op == OP_MOD) {
        /* PostgreSQL's: SIGN of a DECIMAL is one, of other numbers a
         * DOUBLE; ABS and SIGN of NULL are DOUBLEs. */
        if ((op == OP_ABS || op == OP_SIGN) && (type == DB_NULL || type == DB_UNKNOWN)) type = DB_DOUBLE;
        if (!db_unify_types(&type, DB_INTEGER)) goto mismatch;
        *out = op == OP_SIGN ? (type == DB_DECIMAL ? DB_DECIMAL : DB_DOUBLE) : type;
    } else if (type == DB_BINARY && (op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM || op == OP_OCTETS ||
                                     op == OP_CHARS || op == OP_BITS || op == OP_POSITION)) {
        /* Octet lengths, positions and trims of binary strings. */
        *out = op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM ? DB_BINARY : DB_INTEGER;
    } else if (op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM ||
               op == OP_OCTETS || op == OP_CHARS || op == OP_ILIKE || op == OP_LIKE || op == OP_POSITION ||
               op == OP_STARTS_WITH || op == OP_ENDS_WITH || op == OP_BITS || op == OP_SIMILAR) {
        if (!db_unify_types(&type, DB_TEXT)) goto mismatch;
        if (op == OP_ILIKE || op == OP_LIKE || op == OP_STARTS_WITH || op == OP_ENDS_WITH || op == OP_SIMILAR)
            *out = DB_BOOLEAN;
        else if (op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM) *out = DB_TEXT;
        else *out = DB_INTEGER;
    } else if (op == OP_ANY_VALUES || op == OP_ALL_VALUES || op == OP_IN || op == OP_BETWEEN || op == OP_BETWEEN_SYMMETRIC) *out = DB_BOOLEAN;
    else if (op == OP_NULLIF) {
        /* The first argument's type; a NULL's is the other's, as PostgreSQL resolves it. */
        *out = (int)args[0].u.basic.integer;
        if ((*out == DB_NULL || *out == DB_UNKNOWN) && ins->index == 2) *out = (int)args[1].u.basic.integer;
    }
    else *out = type;
    return DB_OK;
mismatch:
    return db_fail(s->db, DB_TYPE, ins->offset, "incompatible scalar expression types");
}

static unsigned long mix32(unsigned long x)
{
    x &= 0xFFFFFFFFUL;
    x ^= x >> 16;
    x = (x * 0x7FEB352DUL) & 0xFFFFFFFFUL;
    x ^= x >> 15;
    x = (x * 0x846CA68BUL) & 0xFFFFFFFFUL;
    x ^= x >> 16;
    return x;
}

/* An exact integer that fits 32 bits, from INTEGER or BIGINT; others hash. */
static unsigned long low_bits(const db_value_t *v)
{
    unsigned long n;
    int k;
    if (v->type == DB_INTEGER) return (unsigned long)v->u.basic.integer & 0xFFFFFFFFUL;
    n = v->u.num.negative ? 0x5BD1E995UL : 0;
    for (k = (int)sizeof(v->u.num.pair) - 1; k >= 0; k--) n = mix32(n * 100 + v->u.num.pair[k]);
    if (!v->u.num.negative && v->u.num.scale == 0) {
        /* Row IDs are below 2^32: keep their value exact. */
        unsigned long exact;
        exact = 0;
        for (k = 4; k >= 0; k--) exact = exact * 100 + v->u.num.pair[k];
        for (k = 5; k < (int)sizeof(v->u.num.pair) && !v->u.num.pair[k]; k++) {}
        if (k == (int)sizeof(v->u.num.pair) && exact <= 0xFFFFFFFFUL) return exact;
    }
    return n;
}

/* TABLESAMPLE: keep a row (BERNOULLI) or a block of 64 row IDs (SYSTEM)
 * when a hash of the seed and the ID falls below the percentage. */
static db_status_t sample(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                          db_value_t *out)
{
    double percent;
    unsigned long id, seed, hash;
    if (args[1].type == DB_NULL)
        return db_fail(s->db, DB_RANGE, ins->offset, "TABLESAMPLE percentage is NULL");
    percent = db_to_double(&args[1]);
    if (!(percent >= 0.0 && percent <= 100.0))
        return db_fail(s->db, DB_RANGE, ins->offset, "TABLESAMPLE percentage must be between 0 and 100");
    out->type = DB_BOOLEAN;
    out->u.basic.integer = 1;
    if (args[0].type == DB_NULL) return DB_OK;
    id = low_bits(&args[0]);
    if (ins->value.u.basic.integer) id /= 64;
    seed = args[2].type == DB_NULL ? s->sample_seed : low_bits(&args[2]);
    hash = mix32(id ^ mix32(seed ^ 0x9E3779B9UL));
    out->u.basic.integer = (double)hash < percent / 100.0 * 4294967296.0;
    return DB_OK;
}

/* SQL TEXT is a counted byte string of UTF-8. Backtrack only to the most
 * recent percent wildcard. A separate pattern pass validates escapes even
 * when a literal mismatch would otherwise end the search early. An
 * underscore matches one character: a lead byte and its continuation
 * bytes (one byte of a binary string), and a percent's next try starts at
 * the next character. Literal bytes match bytes, which in valid UTF-8
 * cannot match from inside a character. */
/* LIKE's literal prefix: the bytes before the pattern's first unescaped %
 * or _, also into out when not NULL. DB_NONE when the pattern ends in an
 * escape, which LIKE refuses. */
size_t db_like_prefix(const char *pattern, size_t size, int esc, char *out)
{
    size_t i, n;
    int open;
    for (i = n = 0, open = 1; i < size; i++) {
        if ((int)(unsigned char)pattern[i] == esc) {
            if (++i == size) return DB_NONE;
        } else if (pattern[i] == '%' || pattern[i] == '_') {
            open = 0;
            continue;
        }
        if (!open) continue;
        if (out) out[n] = pattern[i];
        n++;
    }
    return n;
}

static db_status_t like(db_t *db, const db_instruction_t *ins,
                        const db_value_t *args, db_value_t *out)
{
    db_text_t value, pattern;
    size_t v, p, retry, star;
    int escaped, esc, ch, actual, chars;
    value = args[0].u.basic.text;
    pattern = args[1].u.basic.text;
    chars = args[0].type != DB_BINARY;
    esc = -1;
    if (ins->index == 3) {
        /* PostgreSQL's ESCAPE '' turns escaping off. */
        if (args[2].u.basic.text.size != 1 &&
            !(args[2].u.basic.text.size == 0 && (db->text_mode & DB_TEXT_LIKE_BACKSLASH)))
            return db_fail(db, DB_RANGE, ins->offset, "LIKE ESCAPE requires one byte");
        if (args[2].u.basic.text.size) esc = (unsigned char)args[2].u.basic.text.data[0];
    } else if (db->text_mode & DB_TEXT_LIKE_BACKSLASH) esc = '\\';
    if (esc >= 0) {
        for (p = 0; p < pattern.size; p++)
            if ((unsigned char)pattern.data[p] == esc && ++p == pattern.size)
                return db_fail_state(db, "22025", DB_RANGE, ins->offset, "LIKE pattern must not end with escape character");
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
            actual = (unsigned char)value.data[v];
            if (ins->op == OP_ILIKE) {
                if (ch >= 'A' && ch <= 'Z') ch += 'a'-'A';
                if (actual >= 'A' && actual <= 'Z') actual += 'a'-'A';
            }
            if (!escaped && ch == '_') {
                v++;
                while (chars && v < value.size && ((unsigned char)value.data[v] & 192U) == 128U) v++;
                continue;
            }
            if (ch == actual) {
                v++;
                continue;
            }
        }
        if (star == DB_NONE) return DB_OK;
        p = star;
        v = ++retry;
        while (chars && v < value.size && ((unsigned char)value.data[v] & 192U) == 128U) v++;
        retry = v;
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
    if (args[0].type != DB_BINARY && !db_utf8_length(text, &chars))
        return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for SUBSTRING");
    first = args[1].u.basic.integer;
    if (ins->value.u.basic.integer == 1 || args[0].type == DB_BINARY) {
        /* USING OCTETS: bytes, cut only between characters. */
        unsigned long from, length;
        from = first > 1 ? (unsigned long)(first - 1) : 0;
        start = from < text->size ? (size_t)from : text->size;
        end = text->size;
        if (ins->index == 3) {
            if (args[2].u.basic.integer < 0)
                return db_fail(db, DB_RANGE, ins->offset, "negative SUBSTRING length");
            length = (unsigned long)args[2].u.basic.integer;
            if (first < 1) {
                unsigned long missing;
                missing = 1UL - (unsigned long)first;
                length = length > missing ? length - missing : 0;
            }
            if (length < end - start) end = start + (size_t)length;
        }
        if (args[0].type != DB_BINARY &&
            ((start < text->size && ((unsigned char)text->data[start] & 0xC0) == 0x80) ||
             (end < text->size && ((unsigned char)text->data[end] & 0xC0) == 0x80)))
            return db_fail(db, DB_RANGE, ins->offset, "SUBSTRING USING OCTETS would split a character");
        out->type = args[0].type;
        out->u.basic.text.data = start ? text->data + start : text->data;
        out->u.basic.text.size = end - start;
        return DB_OK;
    }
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
    chars = text->size;
    if (args[0].type != DB_BINARY && !db_utf8_length(text, &chars))
        return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for LEFT or RIGHT");
    count = args[1].u.basic.integer;
    requested = count < 0 ? 0UL - (unsigned long)count : (unsigned long)count;
    keep = requested < chars ? (size_t)requested : chars;
    if (count < 0) keep = chars - keep;
    boundary = args[0].type == DB_BINARY ? (ins->op == OP_LEFT ? keep : chars - keep) :
               skip_chars(text, 0, ins->op == OP_LEFT ? keep : chars - keep);
    out->type = args[0].type;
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
    if (args[0].type != DB_BINARY && (!db_utf8_length(needle, &chars) || !db_utf8_length(&haystack, &chars)))
        return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for POSITION");
    out->type = DB_INTEGER;
    if (!needle->size) { out->u.basic.integer = 1; return DB_OK; }
    if (haystack.size > (unsigned long)LONG_MAX)
        return db_fail(db, DB_LIMIT, ins->offset, "POSITION input exceeds host search limit");
    at = ds_mem_find(haystack.data, haystack.size, needle->data, needle->size, 0);
    if (at >= 0 && (ins->value.u.basic.integer == 1 || args[0].type == DB_BINARY)) {
        /* USING OCTETS, or a binary string: the byte position. */
        if ((unsigned long)at >= (unsigned long)DB_INTEGER_MAX)
            return db_fail(db, DB_RANGE, ins->offset, "POSITION exceeds INTEGER range");
        out->u.basic.integer = at + 1;
    } else if (at >= 0) {
        haystack.size = (size_t)at;
        db_utf8_length(&haystack, &chars);
        if (chars >= (unsigned long)DB_INTEGER_MAX)
            return db_fail(db, DB_RANGE, ins->offset, "POSITION exceeds INTEGER range");
        out->u.basic.integer = (long)chars + 1;
    }
    return DB_OK;
}

/* Return -1 for UNKNOWN. A definite unequal component settles equality
 * even after a NULL; ordering is decided by the first non-equal pair. */
static int row_test(const db_value_t *left, const db_value_t *right,
                    size_t width, db_op_t comparison)
{
    size_t i;
    int cmp, unknown, equality;
    equality = comparison == OP_EQ || comparison == OP_NE ||
               comparison == OP_DISTINCT || comparison == OP_NOT_DISTINCT;
    cmp = unknown = 0;
    for (i = 0; i < width; i++) {
        if ((left[i].type == DB_NULL || right[i].type == DB_NULL) &&
            comparison != OP_DISTINCT && comparison != OP_NOT_DISTINCT) {
            if (!equality) return -1;
            unknown = 1;
        } else {
            cmp = db_compare_values(left+i, right+i);
            if (cmp) break;
        }
    }
    if (!cmp && unknown) return -1;
    if (equality) return (cmp == 0) == (comparison == OP_EQ || comparison == OP_NOT_DISTINCT);
    if (comparison == OP_LT || comparison == OP_LE) return cmp < 0 || (!cmp && comparison == OP_LE);
    return cmp > 0 || (!cmp && comparison == OP_GE);
}

int db_row_test(const db_value_t *left, const db_value_t *right, size_t width, db_op_t comparison)
{
    return row_test(left, right, width, comparison);
}

static int row_between(const db_value_t *row, const db_value_t *lo,
                       const db_value_t *hi, size_t width)
{
    int lower, upper;
    lower = row_test(row, lo, width, OP_GE);
    upper = row_test(row, hi, width, OP_LE);
    if (!lower || !upper) return 0;
    return lower < 0 || upper < 0 ? -1 : 1;
}

/* CAST to VARCHAR(n) or CHAR(n): SQL keeps the first n characters (the
 * rest only raises a warning); CHAR pads with spaces to n. */
static db_status_t cast_characters(db_stmt_t *stmt, const db_instruction_t *ins, db_value_t *out)
{
    const unsigned char *data;
    size_t size, bytes, count, limit, padding;
    char *copy;
    data = (const unsigned char *)out->u.basic.text.data;
    size = out->u.basic.text.size;
    limit = (size_t)ins->value.u.cast.char_limit;
    for (bytes = count = 0; bytes < size && count < limit; count++) {
        bytes++;
        while (bytes < size && (data[bytes] & 0xC0) == 0x80) bytes++;
    }
    padding = ins->value.u.cast.fixed_char && count < limit ? limit - count : 0;
    if (padding) {
        copy = (char *)db_text_alloc(stmt, bytes + padding + 1);
        if (!copy) return db_alloc_error(stmt->db);
        memcpy(copy, data, bytes);
        memset(copy + bytes, ' ', padding);
        copy[bytes + padding] = '\0';
        out->u.basic.text.data = copy;
    }
    out->u.basic.text.size = bytes + padding;
    out->u.basic.integer = ins->value.u.cast.fixed_char;
    return DB_OK;
}

/* Three-valued comparisons for OVERLAPS: 0 false, 1 true, 2 unknown. */
static int compare3(const db_value_t *a, const db_value_t *b, int (*test)(int))
{
    if (a->type == DB_NULL || b->type == DB_NULL) return 2;
    return test(db_compare_values(a, b));
}
static int is_gt(int c) { return c > 0; }
static int is_ge(int c) { return c >= 0; }
static int is_eq(int c) { return c == 0; }
static int is_ne(int c) { return c != 0; }
static int and3(int a, int b) { return !a || !b ? 0 : a == 2 || b == 2 ? 2 : 1; }
static int or3(int a, int b) { return a == 1 || b == 1 ? 1 : a == 2 || b == 2 ? 2 : 0; }
static int not3(int a) { return a == 2 ? 2 : !a; }

/* SQL:2023 8.14: each period runs from its smaller end; the result is
 * (S1 > S2 AND NOT (S1 >= T2 AND T1 >= T2)) OR (S2 > S1 AND NOT (S2 >= T1
 * AND T2 >= T1)) OR (S1 = S2 AND (T1 <> T2 OR T1 = T2)). */
static db_status_t overlaps(db_t *db, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t s[2], t[2], swap;
    db_status_t status;
    int i, r;
    for (i = 0; i < 2; i++) {
        s[i] = args[2 * i];
        t[i] = args[2 * i + 1];
        if (db_is_any_interval(t[i].type)) {
            if (s[i].type == DB_NULL) db_value_clear(&t[i]);
            else {
                status = db_interval_arithmetic(db, OP_ADD, &s[i], &args[2 * i + 1], ins->offset, &t[i]);
                if (status != DB_OK) return status;
            }
        }
        if (s[i].type == DB_NULL || (t[i].type != DB_NULL && db_compare_values(&t[i], &s[i]) < 0)) {
            swap = s[i]; s[i] = t[i]; t[i] = swap;
        }
    }
    r = or3(or3(and3(compare3(&s[0], &s[1], is_gt),
                     not3(and3(compare3(&s[0], &t[1], is_ge), compare3(&t[0], &t[1], is_ge)))),
                and3(compare3(&s[1], &s[0], is_gt),
                     not3(and3(compare3(&s[1], &t[0], is_ge), compare3(&t[1], &t[0], is_ge))))),
            and3(compare3(&s[0], &s[1], is_eq),
                 or3(compare3(&t[0], &t[1], is_ne), compare3(&t[0], &t[1], is_eq))));
    db_value_clear(out);
    if (r != 2) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = r;
    }
    return DB_OK;
}

static int is_le(int c) { return c <= 0; }
static int is_lt(int c) { return c < 0; }

/* Half-open periods [start, end): 0 false, 1 true, 2 unknown. */
static db_status_t period_predicate(db_t *db, const db_instruction_t *ins, const db_value_t *a, db_value_t *out)
{
    int flags, r;
    flags = (int)ins->value.u.basic.integer;
    if (((flags & PERIOD_LEFT_VALUE) && compare3(&a[0], &a[1], is_ge) == 1) ||
        ((flags & PERIOD_RIGHT_VALUE) && compare3(&a[2], &a[3], is_ge) == 1))
        return db_fail(db, DB_RANGE, ins->offset, "invalid period value: the start must precede the end");
    switch (flags & PERIOD_RELATION) {
    case PERIOD_OVERLAPS: r = and3(compare3(&a[0], &a[3], is_lt), compare3(&a[2], &a[1], is_lt)); break;
    case PERIOD_EQUALS: r = and3(compare3(&a[0], &a[2], is_eq), compare3(&a[1], &a[3], is_eq)); break;
    case PERIOD_CONTAINS:
        r = (flags & PERIOD_POINT) ? and3(compare3(&a[0], &a[2], is_le), compare3(&a[2], &a[1], is_lt)) :
            and3(compare3(&a[0], &a[2], is_le), compare3(&a[3], &a[1], is_le));
        break;
    case PERIOD_PRECEDES: r = compare3(&a[1], &a[2], is_le); break;
    case PERIOD_SUCCEEDS: r = compare3(&a[0], &a[3], is_ge); break;
    case PERIOD_IMMEDIATELY_PRECEDES: r = compare3(&a[1], &a[2], is_eq); break;
    default: r = compare3(&a[0], &a[3], is_eq); break;
    }
    db_value_clear(out);
    if (r != 2) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = r;
    }
    return DB_OK;
}

/* Under a case- or accent-insensitive collation both sides of LIKE match
 * folded, the escape character too (F690). */
static db_status_t collated_like(db_stmt_t *stmt, const db_instruction_t *ins,
                                 const db_value_t *args, db_value_t *out)
{
    db_value_t folded[3];
    db_text_t escape;
    db_status_t status;
    int collation;
    if (args[0].type != DB_TEXT || args[1].type != DB_TEXT || !(args[0].zone | args[1].zone))
        return like(stmt->db, ins, args, out);
    collation = db_collate_pick(db_collation_tag(&args[0]), db_collation_tag(&args[1]));
    if (!db_collate_folds(collation)) return like(stmt->db, ins, args, out);
    folded[0] = args[0];
    folded[1] = args[1];
    if (ins->index == 3) {
        folded[2] = args[2];
        if (args[2].type == DB_TEXT && args[2].u.basic.text.size == 1) {
            status = db_collate_fold(stmt, collation, &args[2].u.basic.text, &escape);
            if (status != DB_OK) return status;
            if (escape.size == 1) folded[2].u.basic.text = escape;
        }
    }
    status = db_collate_fold(stmt, collation, &args[0].u.basic.text, &folded[0].u.basic.text);
    if (status == DB_OK) status = db_collate_fold(stmt, collation, &args[1].u.basic.text, &folded[1].u.basic.text);
    if (status != DB_OK) return status;
    return like(stmt->db, ins, folded, out);
}

/* Oracle's, MySQL's and SQL Server's date functions, and period
 * predicates, read a value WITH TIME ZONE as the session's local datetime
 * (as a cast to TIMESTAMP does), and give a result of that type back the
 * same way. */
static int reads_local_time(db_op_t op)
{
    return op == OP_LAST_DAY || op == OP_DAYS_IN_MONTH || op == OP_LEAP_YEAR || op == OP_ADD_MONTHS ||
           op == OP_MONTHS_BETWEEN || op == OP_DATEDIFF || op == OP_TIMESTAMPADD || op == OP_TIMESTAMPDIFF ||
           op == OP_PERIOD_PREDICATE;
}

#define LOCAL_ARGUMENTS 4          /* a period predicate's two periods */

static db_status_t zoned_as_local(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args,
                                  db_value_t *out)
{
    db_value_t local[LOCAL_ARGUMENTS];
    db_status_t status;
    size_t i;
    if (ins->index > LOCAL_ARGUMENTS) return db_fail(stmt->db, DB_TYPE, ins->offset, "too many arguments");
    for (i = 0; i < ins->index; i++) {
        local[i] = args[i];
        if (!db_has_zone(args[i].type)) continue;
        status = db_zone_shift(stmt->db, &args[i], db_session_minutes_at(stmt->db, &args[i]), ins->offset,
                               &local[i]);
        if (status != DB_OK) return status;
        local[i] = db_zone_local(&local[i]);
    }
    status = db_scalar(stmt, ins, local, out);
    if (status != DB_OK || !db_has_zone(ins->result_type) || !db_zone_mixed(out->type, ins->result_type))
        return status;
    return db_zone_from_local(stmt->db, out, db_session_minutes_for(stmt->db, out), ins->offset, out);
}

/* f(..., VARIADIC array): f of the arguments before the array and its
 * elements. A NULL array is no elements to format, and NULL otherwise. */
static db_status_t spread_call(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_instruction_t one;
    db_value_t *elements, *all;
    size_t fixed, count;
    db_status_t status;
    fixed = ins->index - 1;
    if (args[fixed].type == DB_NULL && ins->op != OP_FORMAT) return DB_OK;
    status = db_collection_unpack(stmt->db, &args[fixed], &elements, &count);
    if (status != DB_OK) return status;
    all = (db_value_t *)db_alloc(stmt->db, (fixed + count + 1) * sizeof(*all));
    if (!all) {
        db_free(stmt->db, elements);
        return db_alloc_error(stmt->db);
    }
    if (fixed) memcpy(all, args, fixed * sizeof(*all));
    if (count) memcpy(all + fixed, elements, count * sizeof(*all));
    one = *ins;
    one.index = fixed + count;
    one.value.zone = 0;
    /* The elements are no json operands (db_check_program's marks). */
    if (ins->op == OP_JSONB_BUILD_OBJECT || ins->op == OP_JSONB_BUILD_ARRAY || ins->op == OP_JSON_BUILD_OBJECT ||
        ins->op == OP_JSON_BUILD_ARRAY)
        one.value.u.basic.integer = 0;
    if ((ins->op == OP_JSONB_BUILD_OBJECT || ins->op == OP_JSON_BUILD_OBJECT) && count % 2)
        status = db_fail_state(stmt->db, "22023", DB_TYPE, ins->offset,
                               "argument list must have even number of elements");
    else status = db_scalar(stmt, &one, all, out);
    db_free(stmt->db, all);
    db_free(stmt->db, elements);
    return status;
}

/* PostgreSQL's names of the types (regtype's output). */
static const char *const pg_names[] = {"unknown", "integer", "boolean", "text", "bigint", "numeric", "date",
                                       "time without time zone", "timestamp without time zone",
                                       "double precision", "interval", "interval", "bytea",
                                       "time with time zone", "timestamp with time zone", "jsonb", "interval",
                                       "record"};

const char *db_pg_type_text(int type)
{
    if (db_is_collection(type)) return "array";
    return type >= 0 && (size_t)type < sizeof(pg_names) / sizeof(pg_names[0]) ? pg_names[type] : "unknown";
}

db_status_t db_scalar(db_stmt_t *stmt, const db_instruction_t *ins,
                      const db_value_t *args, db_value_t *out)
{
    db_op_t op;
    size_t i, start, end;
    int unknown, cmp;
    db_value_t lower, upper, trimmed;
    const db_value_t *written;
    db_t *db;
    db = stmt->db;
    op = ins->op;
    written = args;
    db_value_clear(out);
    if (ins->value.zone == DB_VARIADIC_LAST && db_variadic_op(op)) return spread_call(stmt, ins, args, out);
    if (reads_local_time(op))
        for (i = 0; i < ins->index; i++)
            if (db_has_zone(args[i].type)) return zoned_as_local(stmt, ins, args, out);
    if (DB_JSON_OP(op)) return db_json_function(stmt, ins, args, out);
    if (DB_DOC_OP(op)) return db_doc_function(stmt, ins, args, out);
    if (DB_JSONB_OP(op) || DB_JSON_BUILD_OP(op)) return db_jsonb_function(stmt, ins, args, out);
    if (DB_POPULATE_OP(op)) return db_json_populate(stmt, ins, args, out);
    if (op >= OP_RECORD && op <= OP_RECORD_NULL) return db_record_function(stmt, ins, args, out);
    if (op == OP_COLLATE) {
        /* expr COLLATE name: the value under the collation. */
        *out = args[0];
        if (out->type == DB_TEXT) out->zone = (short)(DB_COLLATE_TAG | ins->value.u.basic.integer);
        return DB_OK;
    }
    if (op == OP_ENUM) {
        /* A label of the type: its position, which orders it. */
        long position;
        *out = args[0];
        if (out->type != DB_TEXT) return DB_OK;
        position = db_enum_position(ins->value.u.basic.text.data, &out->u.basic.text);
        if (position < 0) return db_fail_state(db, "22P02", DB_TYPE, ins->offset, "invalid input value for enum");
        out->zone = (short)(DB_ENUM_TAG | position);
        return DB_OK;
    }
    if (op == OP_SUBSTRING || op == OP_LIKE || op == OP_ILIKE) {
        /* Common string functions, NULL on a NULL argument as below. */
        for (i = 0; i < ins->index; i++) if (args[i].type == DB_NULL) return DB_OK;
        return op == OP_SUBSTRING ? substring(db, ins, args, out) : collated_like(stmt, ins, args, out);
    }
    if (op >= OP_ARRAY && op <= OP_ARRAY_ASSIGN) return db_collection_function(stmt, ins, args, out);
    /* pg_trgm's text <-> text, where neither reads as a vector. */
    if (op == OP_L2_DISTANCE && ins->index == 2 && db_trigram_text(&args[0]) && db_trigram_text(&args[1]))
        return db_trigram_distance(db, &args[0], &args[1], out);
    if (op >= OP_L2_DISTANCE && op <= OP_L2_NORMALIZE) return db_vector_function(stmt, ins, args, out);
    if (op >= OP_TO_TSVECTOR && op <= OP_MATCH_AGAINST) return db_fts_function(stmt, ins, args, out);
    if (op >= OP_ST_GEOMFROMTEXT && op <= OP_MBR_EQUALS) return db_spatial_function(stmt, ins, args, out);
    if (op == OP_PIPE && (db_is_collection(args[0].type) || db_is_collection(args[1].type) ||
                          db_is_collection(ins->result_type) || ins->value.u.basic.integer == DB_PIPE_APPEND ||
                          ins->value.u.basic.integer == DB_PIPE_PREPEND))
        return db_collection_concat(stmt, ins, args, out);
    if ((op == OP_CAST || op == OP_TRY_CAST) && db_is_collection(ins->value.type)) {
        db_status_t status;
        status = db_collection_cast(stmt, ins, args, out);
        if (status != DB_OK && op == OP_TRY_CAST && status != DB_NOMEM) {
            db_clear_error(db);
            db_value_clear(out);
            return DB_OK;
        }
        return status;
    }
    if (op == OP_SUBQUERY) return db_subquery(stmt, ins->value.u.query, args, ins->offset, out);
    if (op == OP_OVERLAPS) return overlaps(db, ins, args, out);
    if (op == OP_PERIOD_PREDICATE) return period_predicate(db, ins, args, out);
    if (op == OP_CALL) return db_call_function(stmt, ins, args, out);
    if (op == OP_NORMALIZE || op == OP_IS_NORMALIZED) return db_normalize(stmt, ins, args, out);
    if (op == OP_DOMAIN) {
        db_status_t status;
        status = db_domain_check(ins->value.u.rules, &args[0]);
        if (status != DB_OK) {
            db->error.offset = ins->offset;
            return status;
        }
        *out = args[0];
        return DB_OK;
    }
    if (op >= OP_MR_COLUMN && op <= OP_MR_AGG) return db_match_value(stmt, ins, out);
    if (op == OP_NEXTVAL || op == OP_CURRVAL || op == OP_SETVAL) {
        db_table_t *rel;
        db_sequence_t *seq;
        /* A copy draws NEXTVAL from its range in a write it captures. */
        if (db->reader_copy && (op != OP_NEXTVAL || !(db->reader_copy & DB_COPY_WRITES)))
            return db_reader_refuses(db, "a sequence function");
        rel = ins->value.u.relation;
        seq = rel->sequence ? rel->sequence : rel->identity;
        if (op == OP_NEXTVAL) return db_sequence_next(db, rel, seq, out);
        if (op == OP_CURRVAL) {
            if (!seq->has_last)
                return db_fail(db, DB_STATE, ins->offset, "CURRVAL before NEXTVAL in this session");
            return db_sequence_value(db, seq, &seq->last, out);
        }
        if (args[0].type == DB_NULL) return DB_OK;
        return db_sequence_set(db, rel, seq, &args[0],
                               ins->index < 2 || args[1].type == DB_NULL || args[1].u.basic.integer, out);
    }
    if (op == OP_GROUPING) {
        if (ins->value.type != DB_INTEGER)
            return db_fail(db, DB_TYPE, ins->offset, "GROUPING requires grouped output");
        *out = ins->value;
        return DB_OK;
    }
    if (op == OP_SCALE || op == OP_MIN_SCALE || op == OP_TRIM_SCALE) {
        if (args->type == DB_NULL) { db_value_clear(out); return DB_OK; }
        return db_scale_function(op, args, out);
    }
    if (op == OP_PG_TYPEOF) {
        /* PostgreSQL's names (regtype's output), [] for an array. */
        static const char *const arrays[] = {"unknown[]", "integer[]", "boolean[]", "text[]", "bigint[]",
                                             "numeric[]", "date[]", "time without time zone[]",
                                             "timestamp without time zone[]", "double precision[]", "interval[]",
                                             "interval[]", "bytea[]", "time with time zone[]",
                                             "timestamp with time zone[]", "jsonb[]", "interval[]", "record[]"};
        int base, type;
        if (ins->value.u.basic.text.data) {
            /* A composite type's value: the type's name (plan.c). */
            out->type = DB_TEXT;
            out->u.basic.text = ins->value.u.basic.text;
            return DB_OK;
        }
        /* The declared type when it is known, as PostgreSQL's. */
        type = (int)ins->value.u.basic.integer;
        if (type == DB_NULL || type == DB_UNKNOWN || type < 0) type = (int)args->type;
        base = db_is_collection(type) ? db_element_type(type) : type;
        if (base < 0 || (size_t)base >= sizeof(pg_names) / sizeof(pg_names[0])) base = 0;
        out->type = DB_TEXT;
        out->u.basic.text.data = db_is_collection(type) ? arrays[base] : pg_names[base];
        /* A SMALLINT expression's, as db_check_program found it, and a
         * PostgreSQL type's kept as text. */
        if (ins->value.zone == DB_SMALL_RESULT && base == DB_INTEGER)
            out->u.basic.text.data = db_is_collection(type) ? "smallint[]" : "smallint";
        if (db_small_pg(ins->value.zone) && base == DB_TEXT) {
            static const char *const pg_arrays[DB_PG_TYPES] = {"text[]", "uuid[]", "json[]", "inet[]", "cidr[]",
                                                               "macaddr[]", "macaddr8[]", "int4range[]",
                                                               "int8range[]", "numrange[]", "daterange[]",
                                                               "tsrange[]", "tstzrange[]", "int4multirange[]",
                                                               "int8multirange[]", "nummultirange[]",
                                                               "datemultirange[]", "tsmultirange[]",
                                                               "tstzmultirange[]"};
            out->u.basic.text.data = db_is_collection(type) ? pg_arrays[db_small_pg(ins->value.zone)] :
                                     db_pg_type_name(db_small_pg(ins->value.zone));
        }
        out->u.basic.text.size = strlen(out->u.basic.text.data);
        return DB_OK;
    }
    if (op==OP_TYPEOF) {
        static const char *const names[]={"null","integer","boolean","text","bigint","decimal","date","time",
                                          "timestamp","double","interval year to month","interval day to second",
                                          "binary","time with time zone","timestamp with time zone"};
        const char *name;
        name = (size_t)args->type < sizeof(names) / sizeof(names[0]) ? names[args->type] :
               db_is_array(args->type) ? "array" : db_is_multiset(args->type) ? "multiset" : "unknown";
        out->type=DB_TEXT;
        out->u.basic.text.data=name;
        out->u.basic.text.size=strlen(name);
        return DB_OK;
    }
    if (op == OP_FORMAT && ins->index >= 2 && (db_is_temporal(args[0].type) || db_is_numeric(args[0].type)))
        return db_format_net(stmt, ins, args, out);     /* SQL Server's FORMAT (value, format[, culture]). */
    if ((op >= OP_CONCAT && op <= OP_OVERLAY) || op == OP_FORMAT) return db_string_function(stmt,ins,args,out);
    if (op == OP_ASCII || op == OP_CHR || op == OP_WIDTH_BUCKET) return db_code_function(stmt, ins, args, out);
    if (op == OP_ENCODE || op == OP_DECODE) return db_codec_function(stmt, ins, args, out);
    if (op == OP_TRY_CAST) {
        db_instruction_t cast;
        db_status_t rc;
        cast = *ins;
        cast.op = OP_CAST;
        rc = db_scalar(stmt,&cast,args,out);
        if (rc == DB_RANGE || rc == DB_TYPE) {
            db_clear_error(db);
            db_value_clear(out);
            return DB_OK;
        }
        return rc;
    }
    if (op == OP_ROW_BETWEEN || op == OP_ROW_BETWEEN_SYMMETRIC) {
        size_t width;
        int reverse;
        width = ins->value.u.row_test.width;
        cmp = row_between(args, args+width, args+2*width, width);
        if (op == OP_ROW_BETWEEN_SYMMETRIC && cmp != 1) {
            reverse = row_between(args, args+2*width, args+width, width);
            if (reverse == 1 || cmp == 0) cmp = reverse;
        }
        if (cmp >= 0) { out->type = DB_BOOLEAN; out->u.basic.integer = cmp; }
        return DB_OK;
    }
    if (op == OP_ROW_ANY || op == OP_ROW_ALL || op == OP_ROW_COMPARE) {
        size_t base, width;
        db_op_t comparison;
        int wanted;
        width = op == OP_ROW_COMPARE ? ins->index/2 : ins->value.u.row_test.width;
        comparison = op == OP_ROW_COMPARE ? (db_op_t)ins->value.u.basic.integer :
                                            (db_op_t)ins->value.u.row_test.comparison;
        wanted = op != OP_ROW_ALL;
        unknown = 0;
        for (base = width; base < ins->index; base += width) {
            cmp = row_test(args, args+base, width, comparison);
            if (cmp == wanted) {
                out->type = DB_BOOLEAN;
                out->u.basic.integer = wanted;
                return DB_OK;
            }
            if (cmp < 0) unknown = 1;
        }
        if (!unknown) { out->type = DB_BOOLEAN; out->u.basic.integer = !wanted; }
        return DB_OK;
    }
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
        db_status_t status;
        unknown = 0;
        for (i = 1; i < ins->index; i++) {
            if (args[0].type == DB_NULL || args[i].type == DB_NULL) unknown = 1;
            else {
                status = db_compare_zoned(db, args, &args[i], ins->offset, &cmp);
                if (status != DB_OK) return status;
                if (!cmp) { out->type = DB_BOOLEAN; out->u.basic.integer = 1; return DB_OK; }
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
            db_status_t status;
            if (lo->type == DB_NULL || hi->type == DB_NULL) return DB_OK;
            status = db_compare_zoned(db, lo, hi, ins->offset, &cmp);
            if (status != DB_OK) return status;
            if (cmp > 0) { lo = args+2; hi = args+1; }
        }
        db_apply(db, OP_GE, args, lo, ins->offset, &lower);
        db_apply(db, OP_LE, args, hi, ins->offset, &upper);
        return db_apply(db, OP_AND, &lower, &upper, ins->offset, out);
    }
    if (op == OP_NULLIF) {
        db_status_t status;
        cmp = 1;
        if (args[0].type != DB_NULL && args[1].type != DB_NULL) {
            status = db_compare_zoned(db, args, args + 1, ins->offset, &cmp);
            if (status != DB_OK) return status;
        } else if (args[0].type == DB_NULL && args[1].type == DB_NULL) cmp = 0;
        if (args[1].type == DB_NULL || cmp) *out = args[0];
        return DB_OK;
    }
    /* GREATEST/LEAST ignore NULL inputs. */
    if (op == OP_GREATEST || op == OP_LEAST) {
        db_status_t status;
        for (i = 0; i < ins->index; i++) {
            if (args[i].type == DB_NULL) continue;
            cmp = 0;
            if (out->type != DB_NULL) {
                status = db_compare_zoned(db, &args[i], out, ins->offset, &cmp);
                if (status != DB_OK) return status;
            }
            if (out->type == DB_NULL || (op == OP_LEAST ? cmp < 0 : cmp > 0)) *out = args[i];
        }
        return DB_OK;
    }
    if (op == OP_SAMPLE) return sample(stmt, ins, args, out);
    if (op == OP_ANY_ARRAY || op == OP_ALL_ARRAY) {
        /* Each element compared: ANY true on a true one, ALL false on a
         * false one; else unknown if a comparison was, else ALL's true
         * and ANY's false (an empty array's too). */
        db_value_t *elements, test;
        size_t count;
        int wanted, unknown;
        db_status_t status;
        if (args[1].type == DB_NULL) return DB_OK;
        if (args[1].type == DB_TEXT) {
            /* An int2vector's text: its numbers, spaces between. */
            const char *t;
            size_t n, at, k;
            t = args[1].u.basic.text.data;
            n = args[1].u.basic.text.size;
            elements = (db_value_t *)db_alloc(db, (n / 2 + 1) * sizeof(*elements));
            if (!elements) return db_alloc_error(db);
            count = 0;
            for (at = 0; at < n;) {
                long v;
                int negative;
                while (at < n && t[at] == ' ') at++;
                if (at == n) break;
                negative = t[at] == '-';
                if (negative) at++;
                for (k = at, v = 0; at < n && t[at] >= '0' && t[at] <= '9' && at - k < 10; at++)
                    v = v * 10 + (t[at] - '0');
                if (at == k || (at < n && t[at] != ' ')) {
                    db_free(db, elements);
                    return db_fail_state(db, "22P02", DB_TYPE, ins->offset, "invalid input syntax for type int2vector");
                }
                db_value_clear(&elements[count]);
                elements[count].type = DB_INTEGER;
                elements[count++].u.basic.integer = negative ? -v : v;
            }
            status = DB_OK;
        } else {
            status = db_collection_unpack(db, &args[1], &elements, &count);
            if (status != DB_OK) return status;
        }
        wanted = op == OP_ANY_ARRAY;
        unknown = 0;
        for (i = 0; i < count; i++) {
            db_value_clear(&test);
            if (args[0].type == DB_NULL || elements[i].type == DB_NULL) unknown = 1;
            else {
                long test_op;
                test_op = ins->value.u.basic.integer;
                if (test_op < 0 || test_op == OP_LIKE || test_op == OP_ILIKE) {
                    /* x [NOT] LIKE ANY (patterns): negative for NOT. */
                    db_instruction_t one;
                    db_value_t pair[2];
                    one = *ins;
                    one.op = (db_op_t)(test_op < 0 ? -test_op : test_op);
                    one.index = 2;
                    pair[0] = args[0];
                    pair[1] = elements[i];
                    status = collated_like(stmt, &one, pair, &test);
                    if (status == DB_OK && test_op < 0 && test.type == DB_BOOLEAN)
                        test.u.basic.integer = !test.u.basic.integer;
                } else status = db_apply(db, (db_op_t)test_op, args, &elements[i], ins->offset, &test);
                if (status != DB_OK) break;
                if (test.type == DB_NULL) unknown = 1;
                else if (test.u.basic.integer == wanted) break;
            }
        }
        db_free(db, elements);
        if (status != DB_OK) return status;
        if (i < count) {
            out->type = DB_BOOLEAN;
            out->u.basic.integer = wanted;
        } else if (!unknown) {
            out->type = DB_BOOLEAN;
            out->u.basic.integer = !wanted;
        }
        return DB_OK;
    }
    if (op == OP_PG_CATALOG && ins->index &&
        (args[0].type != DB_NULL || ins->value.u.basic.integer == PGF_NOTIFY))
        return db_pg_function_call(stmt, ins, args, out);   /* format_type(oid, NULL) has a value. */
    if (op == OP_CQL) return db_cql_function_call(stmt, ins, args, out);   /* NULLs mean empty collections. */
    if (op == OP_CONTRIB) return db_contrib_call(stmt, ins, args, out);
    if (op == OP_RAISE_ERROR) {
        /* An application's SQLSTATE: five digits or capitals, not of
         * class 00 (success), NULL none; the message as given (none for
         * NULL). It fails for NULLs too, before they would make it NULL. */
        char state[6], message[256];
        size_t n;
        if (args[0].type != DB_TEXT || args[0].u.basic.text.size != 5 ||
            !memcmp(args[0].u.basic.text.data, "00", 2))
            return db_fail_state(db, "428B3", DB_RANGE, ins->offset, "RAISE_ERROR needs an SQLSTATE of five digits "
                                 "or capital letters, not of class 00");
        for (n = 0; n < 5; n++) {
            state[n] = args[0].u.basic.text.data[n];
            if (!((state[n] >= '0' && state[n] <= '9') || (state[n] >= 'A' && state[n] <= 'Z')))
                return db_fail_state(db, "428B3", DB_RANGE, ins->offset, "RAISE_ERROR needs an SQLSTATE of five "
                                     "digits or capital letters, not of class 00");
        }
        state[5] = '\0';
        n = 0;
        if (args[1].type == DB_TEXT) {
            n = args[1].u.basic.text.size < sizeof(message) - 1 ? args[1].u.basic.text.size : sizeof(message) - 1;
            memcpy(message, args[1].u.basic.text.data, n);
        }
        message[n] = '\0';
        return db_fail_state(db, state, DB_CONSTRAINT, ins->offset, message);
    }
    for (i = 0; i < ins->index; i++) if (args[i].type == DB_NULL) return DB_OK;
    if (op >= OP_LIKE_REGEX && op <= OP_TRANSLATE_REGEX) return db_regex_function(stmt, ins, args, out);
    if (op >= OP_REGEXP_MATCH && op <= OP_REGEXP_NTH) {
        for (i = 0; i < ins->index; i++)
            if (args[i].type == DB_NULL) { db_value_clear(out); return DB_OK; }
        return db_regexp_array(stmt, ins, args, out);
    }
    if ((op == OP_SQRT || op == OP_EXP || op == OP_LN || op == OP_LOG10 || op == OP_LOG) &&
        ins->result_type == DB_DECIMAL) {
        db_value_t exact[2];
        db_column_t decimal;
        db_status_t rc;
        memset(&decimal, 0, sizeof(decimal));
        decimal.type = DB_DECIMAL;
        for (i = 0; i < ins->index && i < 2; i++) {
            exact[i] = args[i];
            if (args[i].type == DB_DOUBLE) {
                /* A DOUBLE bound where a DECIMAL was planned: its fifteen
                 * digits, as PostgreSQL casts one to numeric. */
                rc = db_numeric_assign(db, &decimal, &args[i], &exact[i]);
                if (rc != DB_OK) return rc;
            } else if (!db_is_numeric(args[i].type)) return db_math_function(db, ins, args, out);
        }
        return db_numeric_math(db, op, exact, (int)ins->index, ins->offset, out);
    }
    if (op >= OP_SQRT && op <= OP_PI) return db_math_function(db, ins, args, out);
    if (op == OP_RANDOM || op == OP_UUID || op == OP_MD5 || op == OP_SHA256 || op == OP_SHA1 || op == OP_CRC32)
        return db_digest_function(stmt, ins, args, out);
    if (db->reader_copy && (op == OP_SET_CONFIG || op == OP_ADVISORY ||
                            (op == OP_PG_CATALOG && db_reader_refuses_function((int)ins->value.u.basic.integer))))
        return db_reader_refuses(db, op == OP_SET_CONFIG ? "set_config" : op == OP_ADVISORY ? "an advisory lock" :
                                 "this function of the server's state");
    if (op == OP_SET_CONFIG || op == OP_CURRENT_SETTING) return db_setting_function(stmt, ins, args, out);
    if (op == OP_ADVISORY) return db_advisory_call(stmt, ins, args, out);
    if (op == OP_PG_CATALOG) return db_pg_function_call(stmt, ins, args, out);
    if (op >= OP_TO_CHAR && op <= OP_TO_HEX) return db_format_function(stmt, ins, args, out);
    if (op == OP_PAIR) {
        out->type = (db_type_t)DB_PAIR;
        out->u.pair.y = db_to_double(&args[0]);
        out->u.pair.x = db_to_double(&args[1]);
        return DB_OK;
    }
    if (op == OP_POWER) {
        db_value_t exact[2];
        db_column_t decimal;
        db_status_t rc;
        if (ins->result_type == DB_DOUBLE || !db_is_numeric(args[0].type) || !db_is_numeric(args[1].type) ||
            (ins->result_type != DB_DECIMAL &&
             ((args[0].type != DB_DECIMAL && args[1].type != DB_DECIMAL) || args[0].type == DB_DOUBLE ||
              args[1].type == DB_DOUBLE)))
            return db_math_function(db, ins, args, out);
        /* A DOUBLE bound where a DECIMAL power was planned: its fifteen
         * digits, as PostgreSQL casts one to numeric. */
        memset(&decimal, 0, sizeof(decimal));
        decimal.type = DB_DECIMAL;
        for (i = 0; i < 2; i++) {
            exact[i] = args[i];
            if (args[i].type == DB_DOUBLE) {
                rc = db_numeric_assign(db, &decimal, &args[i], &exact[i]);
                if (rc != DB_OK) return rc;
            }
        }
        return db_numeric_power(db, &exact[0], &exact[1], ins->offset, out);
    }
    if (op == OP_GCD || op == OP_LCM || op == OP_FACTORIAL) {
        unsigned long x,y,a,b,r;
        long v;
        v=args[0].u.basic.integer;
        x = v<0 ? 0UL-(unsigned long)v : (unsigned long)v;
        if (op==OP_FACTORIAL) {
            if (v<0 || v>12) return db_fail(db,DB_RANGE,ins->offset,"INTEGER factorial requires 0 through 12");
            for (r=1; x>1; x--) r*=x;
        } else {
            v=args[1].u.basic.integer;
            y = v<0 ? 0UL-(unsigned long)v : (unsigned long)v;
            a=x; b=y;
            while (b) { r=a%b; a=b; b=r; }
            r=a;
            if (op==OP_LCM && x && y) {
                if (x/a>(unsigned long)DB_INTEGER_MAX/y) goto numeric_range;
                r=(x/a)*y;
            } else if (op==OP_LCM) r=0;
        }
        if (r>(unsigned long)DB_INTEGER_MAX) goto numeric_range;
        out->type=DB_INTEGER; out->u.basic.integer=(long)r; return DB_OK;
numeric_range:
        return db_fail(db,DB_RANGE,ins->offset,"integer out of range");
    }
    if ((op == OP_SHIFT_LEFT || op == OP_SHIFT_RIGHT) && ins->result_type == DB_BOOLEAN)
        return db_inet_compare_op(db, op == OP_SHIFT_LEFT ? DB_INET_SUBNET : DB_INET_SUPERNET, &args[0], &args[1],
                                  ins->offset, out);
    if (op == OP_BIT_COUNT && args[0].type == DB_BINARY) {
        char digits[24];
        unsigned long count;
        size_t k;
        for (k = 0, count = 0; k < args[0].u.basic.text.size; k++) {
            unsigned bits;
            for (bits = (unsigned char)args[0].u.basic.text.data[k]; bits; bits &= bits - 1U) count++;
        }
        sprintf(digits, "%lu", count);
        return db_parse_number(db, digits, strlen(digits), 0, DB_BIGINT, ins->offset, out);
    }
    if (op >= OP_BITAND && op <= OP_BIT_COUNT) {
        db_bitwise(op, args, &args[ins->index-1], out);
        return DB_OK;
    }
    if (op >= OP_MYSQL_WEEK && op <= OP_DATENAME) return db_dialect_date_function(stmt, ins, args, out);
    if (op == OP_MYSQL_DATE_ADD) {
        db_status_t rc;
        rc = db_apply(db, ins->value.u.basic.integer ? OP_SUB : OP_ADD, &args[0], &args[1], ins->offset, out);
        if (rc == DB_OK && ins->result_type == DB_DATE && out->type == DB_TIMESTAMP) {
            out->type = DB_DATE;
            out->u.temporal.second = out->u.temporal.microsecond = 0;
        }
        return rc;
    }
    if (op == OP_CAST && ins->value.u.cast.style) return db_convert_styled(stmt, ins, args, out);
    if (op == OP_TRUNC && db_is_temporal(args[0].type)) {
        db_instruction_t trunc;
        trunc = *ins;
        trunc.op = OP_ORACLE_TRUNC;
        return db_dialect_date_function(stmt, &trunc, args, out);
    }
    if (op >= OP_SQLITE_DATE && op <= OP_SQLITE_STRFTIME) {
        if (ins->result_type == DB_DATE || ins->result_type == DB_TIME) {
            /* MySQL's DATE(datetime) and TIME(datetime). */
            db_instruction_t cast;
            memset(&cast, 0, sizeof(cast));
            cast.op = OP_CAST;
            cast.index = 1;
            cast.offset = ins->offset;
            cast.value.type = (db_type_t)ins->result_type;
            cast.value.u.cast.precision = 6;
            return db_scalar(stmt, &cast, args, out);
        }
        return db_sqlite_date_function(stmt, ins, args, out);
    }
    if (op >= OP_YEAR) return db_temporal_function(db,ins,args,out);
    if (op == OP_CAST && ins->value.type == DB_JSONB) {
        /* Text parsed into a document, in the statement's text. */
        db_value_t parsed;
        db_status_t status;
        size_t size;
        char *copy;
        if (args->type == DB_JSONB) {
            *out = *args;
            return DB_OK;
        }
        status = db_jsonb_value(db, args->u.basic.text.data, args->u.basic.text.size, ins->offset, &parsed);
        if (status != DB_OK) return status;
        size = parsed.u.basic.text.size;
        copy = (char *)db_text_alloc(stmt, size + 1);
        if (copy) memcpy(copy, parsed.u.basic.text.data, size);
        db_value_release(db, &parsed);
        if (!copy) return db_alloc_error(db);
        out->type = DB_JSONB;
        out->u.basic.text.data = copy;
        out->u.basic.text.size = size;
        return DB_OK;
    }
    if (op == OP_CAST && args->type == DB_TEXT && ins->value.type != DB_TEXT && ins->value.type != DB_BINARY) {
        /* A character string loses its leading and trailing spaces before
         * it is read as a number, datetime, interval or boolean (6.13). */
        const char *data;
        size_t size;
        data = args->u.basic.text.data;
        size = args->u.basic.text.size;
        if (size && (data[0] == ' ' || data[size - 1] == ' ')) {
            while (size && *data == ' ') { data++; size--; }
            while (size && data[size - 1] == ' ') size--;
            trimmed = *args;
            trimmed.u.basic.text.data = data;
            trimmed.u.basic.text.size = size;
            args = &trimmed;
        }
    }
    if (op == OP_CAST && ins->value.type == DB_BOOLEAN) {
        long bit;
        if (args->type==DB_TEXT) {
            /* TRUE, FALSE and UNKNOWN, and PostgreSQL's t, y, yes, on, 1
             * and f, n, no, off, 0, in any case. */
            static const char *const words[] = {"t", "true", "y", "yes", "on", "1",
                                                "f", "false", "n", "no", "off", "0"};
            char word[8];
            const char *t;
            size_t n, k;
            t = args->u.basic.text.data;
            n = args->u.basic.text.size;
            while (n && (*t == ' ' || *t == '\t' || *t == '\n' || *t == '\r')) { t++; n--; }
            while (n && (t[n - 1] == ' ' || t[n - 1] == '\t' || t[n - 1] == '\n' || t[n - 1] == '\r')) n--;
            if (n>7) goto bad_boolean;
            for (i=0;i<n;i++) {
                int c=(unsigned char)t[i];
                word[i]=(char)(c>='A' && c<='Z' ? c+'a'-'A' : c);
            }
            word[n] = '\0';
            if (!strcmp(word, "unknown")) return DB_OK;
            for (k = 0; k < sizeof(words) / sizeof(words[0]) && strcmp(word, words[k]); k++) {}
            if (k == sizeof(words) / sizeof(words[0])) goto bad_boolean;
            bit = k < 6;
        } else if (args->type == DB_INTEGER) bit = args->u.basic.integer != 0;   /* PostgreSQL's: not 0 */
        else {
            bit=args->u.basic.integer;
            if (bit!=0 && bit!=1) goto bad_boolean;
        }
        out->type=DB_BOOLEAN; out->u.basic.integer=bit; return DB_OK;
bad_boolean:
        return db_fail(db,DB_RANGE,ins->offset,"invalid BOOLEAN representation");
    }
    if (op == OP_CAST && ins->value.type == DB_BINARY) {
        /* To a binary string: its octets, or a text's UTF-8 bytes; cut to
         * the length (a cast truncates) and padded with X'00' if fixed.
         * BYTEA reads a text as PostgreSQL's bytea input: \x hex, or the
         * bytes with \\ and \ooo escapes. */
        size_t size, limit;
        char *copy;
        out->type = DB_BINARY;
        out->u.basic.text = args->u.basic.text;
        out->u.basic.integer = 0;
        if (ins->value.u.cast.bytea && args->type == DB_TEXT) {
            db_status_t read;
            copy = (char *)db_text_alloc(stmt, args->u.basic.text.size + 1);
            if (!copy) return db_alloc_error(db);
            read = db_bytea_input(db, args->u.basic.text.data, args->u.basic.text.size, copy, &size, ins->offset);
            if (read != DB_OK) return read;
            copy[size] = '\0';
            out->u.basic.text.data = copy;
            out->u.basic.text.size = size;
        }
        size = out->u.basic.text.size;
        if (ins->value.u.cast.char_limit > 0) {
            limit = (size_t)ins->value.u.cast.char_limit;
            if (size > limit) out->u.basic.text.size = size = limit;
            if (ins->value.u.cast.fixed_char && size < limit) {
                copy = (char *)db_text_alloc(stmt, limit + 1);
                if (!copy) return db_alloc_error(db);
                if (size) memcpy(copy, out->u.basic.text.data, size);
                memset(copy + size, 0, limit - size + 1);
                out->u.basic.text.data = copy;
                out->u.basic.text.size = limit;
            }
        }
        return DB_OK;
    }
    if (op == OP_CAST && ins->value.type == DB_TEXT) {
        char buf[DB_VALUE_TEXT], *copy;
        size_t len;
        out->type = DB_TEXT;
        if (args->type == DB_BINARY) {
            /* A binary string read as UTF-8. */
            if (!db_utf8_length(&args->u.basic.text, &len))
                return db_fail(db, DB_TYPE, ins->offset, "binary string is not valid UTF-8");
            out->u.basic.text = args->u.basic.text;
        } else if (args->type == DB_TEXT) out->u.basic.text = args->u.basic.text;
        else if (args->type == DB_JSONB) {
            /* A document as PostgreSQL prints jsonb. */
            len = db_jsonb_value_text(args, DB_JSONB_TEXT_SQL, NULL, 0);
            copy = (char *)db_text_alloc(stmt, len + 1);
            if (!copy) return db_alloc_error(db);
            (void)db_jsonb_value_text(args, DB_JSONB_TEXT_SQL, copy, len + 1);
            copy[len] = '\0';
            out->u.basic.text.data = copy;
            out->u.basic.text.size = len;
        } else if (args->type == DB_BOOLEAN) {
            /* SQL's TRUE and FALSE, or PostgreSQL's true and false. */
            if (db->settings[DB_SETTING_BOOLEAN_TEXT]) out->u.basic.text.data = args->u.basic.integer ? "true" : "false";
            else out->u.basic.text.data = args->u.basic.integer ? "TRUE" : "FALSE";
            out->u.basic.text.size = args->u.basic.integer ? 4 : 5;
        } else if (args->type == DB_RECORD) {
            /* A record as PostgreSQL writes it, (1,x). */
            db_status_t status;
            status = db_record_text_value(stmt, args, out);
            if (status != DB_OK) return status;
        } else if (db_is_collection(args->type)) {
            len = db_array_pg_text(args->type, &args->u.basic.text, NULL, 0);
            copy = (char *)db_text_alloc(stmt, len + 1);
            if (!copy) return db_alloc_error(db);
            (void)db_array_pg_text(args->type, &args->u.basic.text, copy, len);
            copy[len] = '\0';
            out->u.basic.text.data = copy;
            out->u.basic.text.size = len;
        } else {
            len = db_is_any_interval(args->type) ? db_format_interval(args,buf) :
                  db_is_temporal(args->type) ? db_format_reading(db,args,buf) :
                  args->type == DB_DOUBLE ? db_format_double(args->u.real,buf) : db_format_number(args,buf);
            copy = (char *)db_text_alloc(stmt,len+1);
            if (!copy) return db_alloc_error(db);
            memcpy(copy,buf,len+1);
            out->u.basic.text.data = copy;
            out->u.basic.text.size = len;
        }
        out->u.basic.integer = 0;
        if (ins->value.u.cast.pg_type) {
            /* To a PostgreSQL type kept as text: checked and written. */
            db_status_t status;
            char normal[DB_PG_TEXT], *grown, *wrapped;
            int pg;
            pg = ins->value.u.cast.pg_type;
            wrapped = NULL;
            if (db_pg_range(pg) && db_collation_tag(args) &&
                db_pg_multirange(DB_PG_INT4RANGE + (db_collation_tag(args) & 0x7F) - DB_COLLATE_RANGE - 1)) {
                char message[120];
                sprintf(message, "cannot cast type %s to %s",
                        db_pg_type_name(DB_PG_INT4RANGE + (db_collation_tag(args) & 0x7F) - DB_COLLATE_RANGE - 1),
                        db_pg_type_name(pg));
                return db_fail_state(db, "42846", DB_TYPE, ins->offset, message);
            }
            if (db_pg_multirange(pg) && (db_collation_tag(args) & 0x7F) == db_range_collation(db_range_of(pg))) {
                /* A range to its multirange: the one range, or none. */
                wrapped = (char *)db_text_alloc(stmt, out->u.basic.text.size + 3);
                if (!wrapped) return db_alloc_error(db);
                len = 0;
                wrapped[len++] = '{';
                if (out->u.basic.text.size != 5 || memcmp(out->u.basic.text.data, "empty", 5)) {
                    memcpy(wrapped + len, out->u.basic.text.data, out->u.basic.text.size);
                    len += out->u.basic.text.size;
                }
                wrapped[len++] = '}';
                wrapped[len] = '\0';
                out->u.basic.text.data = wrapped;
                out->u.basic.text.size = len;
            }
            status = db_pg_normal(db, pg, &out->u.basic.text, ins->offset, normal, &len, &grown);
            if (status != DB_OK) return status;
            /* A range compares as one, under its own collation. */
            if (db_pg_ranged(pg)) out->zone = (short)(DB_COLLATE_TAG | db_range_collation(pg));
            if (len == DB_NONE) return DB_OK;
            copy = (char *)db_text_alloc(stmt, len + 1);
            if (!copy) { db_free(db, grown); return db_alloc_error(db); }
            memcpy(copy, grown ? grown : normal, len);
            copy[len] = '\0';
            db_free(db, grown);
            out->u.basic.text.data = copy;
            out->u.basic.text.size = len;
            return DB_OK;
        }
        return ins->value.u.cast.char_limit > 0 ? cast_characters(stmt, ins, out) : DB_OK;
    }
    if (op == OP_CAST && ins->value.type == DB_INTERVAL) {
        int qualifier;
        db_status_t status;
        qualifier = ins->value.u.cast.precision;
        if (args->type == DB_TEXT)
            return db_pgi_parse(db, args->u.basic.text.data, args->u.basic.text.size, qualifier,
                                ins->value.u.cast.scale, ins->offset, out);
        if (db_is_numeric(args->type)) {
            /* CAST(5 AS INTERVAL DAY): the class's, then PostgreSQL's. */
            db_value_t single;
            status = db_interval_from_number(db, qualifier, args, ins->offset, &single);
            if (status != DB_OK) return status;
            args = &single;
            status = db_pgi_from(db, args, ins->offset, out);
        } else status = db_pgi_from(db, args, ins->offset, out);
        if (status == DB_OK) db_pgi_qualify(out, qualifier, ins->value.u.cast.scale);
        return status;
    }
    if (op == OP_CAST && args->type == DB_INTERVAL && ins->value.type == DB_TIME) {
        /* Its time of day: the time modulo 24 hours. */
        long months, days, micros, day;
        db_pgi_of(args, &months, &days, &micros);
        day = 86400L * 1000000L;
        micros %= day;
        if (micros < 0) micros += day;
        db_value_clear(out);
        out->type = DB_TIME;
        out->u.temporal.second = micros / 1000000L;
        out->u.temporal.microsecond = micros % 1000000L;
        return db_temporal_precision(db, out, ins->value.u.cast.precision, ins->offset);
    }
    if (op == OP_CAST && db_is_interval(ins->value.type) && args->type == DB_INTERVAL) {
        /* PostgreSQL's interval as a class: months, or days and time. */
        long months, days, micros;
        char text[80];
        db_status_t status;
        db_pgi_of(args, &months, &days, &micros);
        if (ins->value.type == DB_INTERVAL_YM) sprintf(text, "%ld", months);
        else {
            long whole;
            whole = days * 86400L + micros / 1000000L;
            micros %= 1000000L;
            if (whole < 0 && micros > 0) { whole++; micros -= 1000000L; }
            else if (whole > 0 && micros < 0) { whole--; micros += 1000000L; }
            sprintf(text, "%s%ld.%06ld", whole < 0 || micros < 0 ? "-" : "", whole < 0 ? -whole : whole,
                    micros < 0 ? -micros : micros);
        }
        {
            db_value_t number;
            int field;
            field = ins->value.type == DB_INTERVAL_YM ? DB_FIELD_MONTH : DB_FIELD_SECOND;
            status = db_parse_number(db, text, strlen(text), 0, DB_DECIMAL, ins->offset, &number);
            if (status == DB_OK)
                status = db_interval_from_number(db, DB_QUALIFIER(field, field), &number, ins->offset, out);
        }
        if (status != DB_OK) return status;
        return db_interval_assign(db, ins->value.u.cast.precision ? ins->value.u.cast.precision :
                                  ins->value.type == DB_INTERVAL_YM ? DB_QUALIFIER(DB_FIELD_YEAR, DB_FIELD_MONTH) :
                                  DB_QUALIFIER(DB_FIELD_DAY, DB_FIELD_SECOND), ins->value.u.cast.scale, out,
                                  ins->offset);
    }
    if (op == OP_CAST && db_is_interval(ins->value.type)) {
        int qualifier;
        db_status_t status;
        qualifier = ins->value.u.cast.precision;
        if (args->type == DB_TEXT) {
            /* The qualifier's format, else quantities with units. */
            status = DB_RANGE;
            if (qualifier)
                status = db_parse_interval(db, args->u.basic.text.data, args->u.basic.text.size, qualifier,
                                           ins->offset, out);
            if (status != DB_OK) {
                db_clear_error(db);
                status = db_parse_interval_units(db, args->u.basic.text.data, args->u.basic.text.size,
                                                 ins->value.type, ins->offset, out);
            }
        } else if (args->type == ins->value.type) {
            *out = *args;
            status = DB_OK;
        } else status = db_interval_from_number(db, qualifier ? qualifier :
                                                DB_QUALIFIER(DB_FIELD_SECOND, DB_FIELD_SECOND), args, ins->offset, out);
        if (status != DB_OK) return status;
        return db_interval_assign(db, qualifier ? qualifier : DB_QUALIFIER(DB_FIELD_DAY, DB_FIELD_SECOND),
                                  ins->value.u.cast.scale, out, ins->offset);
    }
    if (op == OP_CAST && db_is_temporal(ins->value.type)) {
        if (args->type == DB_TEXT) {
            db_status_t status;
            status = db_parse_temporal(db,args->u.basic.text.data,args->u.basic.text.size,
                                       ins->value.type,ins->offset,out);
            if (status != DB_OK) return status;
        } else {
            /* Into or out of a time zone through the session's zone. */
            db_value_t moved;
            db_status_t status;
            int target;
            target = (int)ins->value.type;
            moved = *args;
            status = DB_OK;
            if (db_has_zone(target) && !db_has_zone(args->type))
                status = db_zone_from_local(db, args, db_session_minutes_for(db, args), ins->offset, &moved);
            else if (!db_has_zone(target) && args->type == DB_TIME_TZ && db->settings[DB_SETTING_TIMESTAMPTZ_MODEL])
                moved = db_zone_local(args);        /* PostgreSQL's timetz_time: the time as written. */
            else if (!db_has_zone(target) && db_has_zone(args->type)) {
                status = db_zone_shift(db, args, db_session_minutes_at(db, args), ins->offset, &moved);
                moved = db_zone_local(&moved);
            } else if (target == DB_TIME_TZ && args->type == DB_TIMESTAMP_TZ)
                moved = db_zone_reading(db, args);  /* PostgreSQL's: the session's time and offset. */
            if (status != DB_OK) return status;
            if (db_infinite(&moved) && db_zoneless(target) == DB_TIME) {
                /* Infinity has no time of day: NULL, as in PostgreSQL. */
                db_value_clear(out);
                return DB_OK;
            }
            *out = db_temporal_part(ins->value.type, moved.u.temporal);
            if (db_has_zone(target)) out->zone = moved.zone;
        }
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
        if (args->type == DB_TEXT && target.type == DB_DOUBLE)
            return db_parse_double(db,args->u.basic.text.data,args->u.basic.text.size,ins->offset,out);
        if (args->type == DB_BOOLEAN) {
            db_value_clear(&parsed);
            parsed.type = DB_INTEGER;
            parsed.u.basic.integer = args->u.basic.integer != 0;
            args = &parsed;
        }
        if (args->type == DB_TEXT) {
            /* An integer's text takes no exponent, as PostgreSQL's. */
            status = db_parse_exact(db, args->u.basic.text.data, args->u.basic.text.size, 0, DB_DECIMAL,
                                    target.type == DB_DECIMAL, ins->offset, &parsed);
            if (status != DB_OK && status != DB_RANGE) return status;
            args = &parsed;
            if (status == DB_OK) status = db_numeric_assign(db, &target, args, out);
            if (status == DB_RANGE && (target.type == DB_INTEGER || target.type == DB_BIGINT)) {
                /* PostgreSQL's words for its integer types' input. */
                char message[200];
                sprintf(message, "value \"%.*s\" is out of range for type %s",
                        written->u.basic.text.size > 100 ? 100 : (int)written->u.basic.text.size,
                        written->u.basic.text.data,
                        target.type == DB_BIGINT ? "bigint" : target.smallint ? "smallint" : "integer");
                return db_fail(db, DB_RANGE, ins->offset, message);
            }
            return status;
        }
        return db_numeric_assign(db,&target,args,out);
    }
    if (op == OP_ROUND || op == OP_TRUNC || op == OP_FLOOR || op == OP_CEIL) {
        if (ins->index == 2 && (args[0].type != DB_DOUBLE || ins->result_type == DB_DECIMAL)) {
            db_value_t exact;
            exact = args[0];
            if (exact.type == DB_DOUBLE) {
                /* A DOUBLE bound where an exact number was planned: its
                 * fifteen digits, as PostgreSQL casts one to numeric. */
                db_column_t decimal;
                db_status_t rc;
                memset(&decimal, 0, sizeof(decimal));
                decimal.type = DB_DECIMAL;
                rc = db_numeric_assign(db, &decimal, &args[0], &exact);
                if (rc != DB_OK) return rc;
            }
            return db_round_places(db, op, &exact, args[1].u.basic.integer, ins->offset, out);
        }
        if (op == OP_ROUND && args[0].type == DB_DOUBLE && ins->index == 1)
            return db_round_even(db, args[0].u.real, ins->offset, out);
        return db_round_number(db, op, args, ins->index == 2 ? args[1].u.basic.integer : 0,
                               ins->offset, out);
    }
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
    if (op == OP_ILIKE || op == OP_LIKE) return collated_like(stmt, ins, args, out);
    if (op == OP_SUBSTRING_SIMILAR) {
        if (args[2].u.basic.text.size != 1)
            return db_fail(db, DB_RANGE, ins->offset, "SUBSTRING SIMILAR ESCAPE requires one byte");
        return db_similar_substring(db, &args[0].u.basic.text, &args[1].u.basic.text,
                                    (unsigned char)args[2].u.basic.text.data[0], ins->offset, out);
    }
    if (op == OP_SIMILAR) {
        int match, escape;
        db_status_t status;
        escape = -1;
        if (ins->index == 3) {
            if (args[2].u.basic.text.size != 1)
                return db_fail(db, DB_RANGE, ins->offset, "SIMILAR TO ESCAPE requires one byte");
            escape = (unsigned char)args[2].u.basic.text.data[0];
        }
        status = db_similar(db, &args[0].u.basic.text, &args[1].u.basic.text, escape, ins->offset, &match);
        if (status != DB_OK) return status;
        out->type = DB_BOOLEAN;
        out->u.basic.integer = match;
        return DB_OK;
    }
    if (op == OP_MOD) return db_apply(db, OP_REM, args, args+1, ins->offset, out);
    if ((op == OP_SIGN || op == OP_ABS) && args[0].type == DB_DOUBLE) {
        if (op == OP_ABS) return db_double_value(db, args[0].u.real < 0 ? -args[0].u.real : args[0].u.real,
                                                 ins->offset, out);
        out->type = DB_INTEGER;
        out->u.basic.integer = (args[0].u.real > 0) - (args[0].u.real < 0);
        return DB_OK;
    }
    if (op == OP_SIGN && db_is_wide(args[0].type)) {
        db_value_t zero;
        db_value_clear(&zero); zero.type = DB_INTEGER;
        out->type = DB_INTEGER;
        out->u.basic.integer = db_numeric_compare(args,&zero);
        return DB_OK;
    }
    if (op == OP_ABS && db_is_interval(args[0].type)) {
        if (!args[0].u.num.negative) { *out = args[0]; return DB_OK; }
        return db_apply(db, OP_NEG, args, args, ins->offset, out);
    }
    if (op == OP_ABS && (db_is_wide(args[0].type) ? args[0].u.num.negative : args[0].u.basic.integer < 0))
        return db_apply(db, OP_NEG, args, args, ins->offset, out);
    *out = args[0];
    if (op == OP_SIGN) out->u.basic.integer = (out->u.basic.integer > 0) - (out->u.basic.integer < 0);
    if (op == OP_OCTETS || op == OP_CHARS || op == OP_BITS) {
        size_t length;
        length = out->u.basic.text.size;
        if (op == OP_CHARS && args[0].type != DB_BINARY && !db_utf8_length(&out->u.basic.text, &length))
            return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for character length");
        if (length > (unsigned long)DB_INTEGER_MAX / (op == OP_BITS ? 8UL : 1UL))
            return db_fail(db, DB_RANGE, ins->offset, "text length exceeds INTEGER range");
        out->type = DB_INTEGER;
        out->u.basic.integer = (long)length * (op == OP_BITS ? 8 : 1);
    }
    if ((op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM) && args[0].type == DB_BINARY) {
        /* Binary trims (6.31): X'00', one given octet, or a set of octets. */
        const char *set;
        size_t width;
        set = "";
        width = 1;
        if (ins->index == 2) {
            set = args[1].u.basic.text.data;
            width = args[1].u.basic.text.size;
            if (!ins->value.u.basic.integer && width != 1)
                return db_fail(db, DB_RANGE, ins->offset, "a binary TRIM takes one octet");
        }
        start = 0; end = out->u.basic.text.size;
        if (op != OP_RTRIM)
            while (start < end && memchr(set, out->u.basic.text.data[start], width)) start++;
        if (op != OP_LTRIM)
            while (start < end && memchr(set, out->u.basic.text.data[end - 1], width)) end--;
        if (start) out->u.basic.text.data += start;
        out->u.basic.text.size = end - start;
        out->u.basic.integer = 0;
        return DB_OK;
    }
    if ((op == OP_TRIM || op == OP_LTRIM || op == OP_RTRIM) && ins->index == 2 && ins->value.u.basic.integer) {
        /* LTRIM, RTRIM and BTRIM with a set of characters (SQL:2023 T056). */
        const db_text_t *set;
        size_t at, next, k, chars;
        set = &args[1].u.basic.text;
        if (!db_utf8_length(set, &chars) || !db_utf8_length(&out->u.basic.text, &chars))
            return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for trim characters");
        start = 0; end = out->u.basic.text.size;
        while (op != OP_RTRIM && start < end) {
            for (next = start + 1; next < end && ((unsigned char)out->u.basic.text.data[next] & 0xC0) == 0x80; next++) {}
            for (k = 0; k + (next - start) <= set->size; k = at) {
                for (at = k + 1; at < set->size && ((unsigned char)set->data[at] & 0xC0) == 0x80; at++) {}
                if (at - k == next - start && !memcmp(set->data + k, out->u.basic.text.data + start, at - k)) break;
            }
            if (k + (next - start) > set->size) break;
            start = next;
        }
        while (op != OP_LTRIM && start < end) {
            for (next = end - 1; next > start && ((unsigned char)out->u.basic.text.data[next] & 0xC0) == 0x80; next--) {}
            for (k = 0; k + (end - next) <= set->size; k = at) {
                for (at = k + 1; at < set->size && ((unsigned char)set->data[at] & 0xC0) == 0x80; at++) {}
                if (at - k == end - next && !memcmp(set->data + k, out->u.basic.text.data + next, at - k)) break;
            }
            if (k + (end - next) > set->size) break;
            end = next;
        }
        if (start) out->u.basic.text.data += start;
        out->u.basic.text.size = end - start;
        out->u.basic.integer = 0;
        return DB_OK;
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
