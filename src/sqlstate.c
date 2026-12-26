#include "internal.h"

/* SQLSTATE (SQL:2023 24.1): every failure carries a five-character code,
 * class then subclass. Standard subclasses are used where the standard has
 * one; others are implementation-defined (subclasses starting with 5-9 or
 * I-Z), following the codes PostgreSQL made familiar. A failure's code
 * follows from its status and, for finer subclasses, its message, so the
 * many places that report failures need not each choose one. */

typedef struct sqlstate_rule {
    db_status_t code;              /* DB_OK: any status. */
    const char *fragment;
    const char *state;
} sqlstate_rule_t;

static const sqlstate_rule_t rules[] = {
    /* Cardinality, data and integrity, whatever the status. */
    { DB_OK, "returned multiple rows", "21000" },
    { DB_CONSTRAINT, "the routine is overloaded", "42725" },
    { DB_NOT_FOUND, "no routine of the name takes these parameters", "42883" },
    { DB_NOT_FOUND, "no overload of the function takes these arguments", "42883" },
    { DB_STATE, "a routine cannot end or start transactions", "2D000" },
    { DB_OK, "execute immediate of a null statement", "22004" },
    { DB_OK, "cannot change a target row twice", "21000" },
    { DB_OK, "division by zero", "22012" },
    { DB_OK, "character limit exceeded", "22001" },
    { DB_OK, "binary length limit exceeded", "22001" },
    { DB_OK, "unknown encoding", "22023" },
    { DB_OK, "unknown prepared statement", "26000" },
    { DB_OK, "unknown cursor", "34000" },
    { DB_OK, "duplicate cursor name", "42P03" },
    { DB_OK, "cursor is not open", "24000" },
    { DB_OK, "cursor is already open", "24000" },
    { DB_OK, "cursor is not on a row", "24000" },
    { DB_OK, "cursor is not scrollable", "24000" },
    { DB_OK, "cursor is not updatable", "24000" },
    { DB_OK, "the cursor does not read that table", "24000" },
    { DB_OK, "the cursor's row is gone", "24000" },
    { DB_OK, "a for update cursor needs", "24000" },
    { DB_OK, "one value per parameter", "07001" },
    { DB_OK, "takes values, not parameters", "07001" },
    { DB_OK, "takes no parameters", "07001" },
    { DB_OK, "invalid encoded binary string", "22023" },
    { DB_OK, "invalid row version", "2201H" },
    { DB_OK, "invalid period value", "22020" },
    { DB_OK, "for portion of bounds", "22020" },
    { DB_OK, "violates with check option", "44000" },
    { DB_OK, "duplicate key violates", "23505" },
    { DB_OK, "duplicate primary key", "23505" },
    { DB_OK, "overlapping periods", "23P01" },
    { DB_OK, "violates foreign key", "23503" },
    { DB_OK, "still referenced from", "23503" },
    { DB_OK, "match full foreign key", "23503" },
    { DB_OK, "violates check constraint", "23514" },
    { DB_OK, "check constraint failed", "23514" },
    { DB_OK, "must start before it ends", "23514" },
    { DB_OK, "not null constraint failed", "23502" },
    { DB_OK, "contains null values", "23502" },
    { DB_OK, "required insert column omitted", "23502" },
    { DB_OK, "violated", "23000" },
    { DB_OK, "read only transaction", "25006" },
    { DB_OK, "paged database is read-only", "25006" },
    { DB_OK, "transaction already active", "25001" },
    { DB_OK, "set transaction must come before", "25001" },
    { DB_OK, "no active transaction", "25P01" },
    { DB_OK, "set transaction needs an open transaction", "25P01" },
    { DB_OK, "savepoint", "3B001" },
    { DB_OK, "parameter is not bound", "07002" },
    { DB_OK, "parameter index out of range", "07009" },
    { DB_OK, "cannot modify sql data", "2F002" },
    { DB_OK, "sequence reached its", "2200H" },
    { DB_OK, "invalid exact numeric literal", "22018" },
    { DB_OK, "precision text", "22018" },
    { DB_OK, "representation", "22018" },
    { DB_OK, "interval text", "22006" },
    { DB_OK, "trim requires", "22027" },
    { DB_OK, "utf-8", "22021" },
    /* Data exceptions. */
    { DB_RANGE, "ntile", "22014" },
    { DB_RANGE, "nth_value", "22016" },
    { DB_RANGE, "frame offset", "22013" },
    { DB_RANGE, "window offset", "22013" },
    { DB_RANGE, "width_bucket", "2201G" },
    { DB_RANGE, "logarithm", "2201E" },
    { DB_RANGE, "sqrt", "2201F" },
    { DB_RANGE, "power", "2201F" },
    { DB_RANGE, "raised to a", "2201F" },
    { DB_RANGE, "tablesample", "2202H" },
    { DB_RANGE, "row count", "2201W" },
    { DB_RANGE, "fetch percent", "2201W" },
    { DB_RANGE, "incomplete like escape", "22025" },
    { DB_RANGE, "escape requires one", "22019" },
    { DB_RANGE, "escaped double quotes", "2200C" },
    { DB_RANGE, "regular expression", "2201B" },
    { DB_RANGE, "trim requires", "22027" },
    { DB_RANGE, "substring", "22011" },
    { DB_RANGE, "overlay", "22011" },
    { DB_RANGE, "invalid interval text", "22006" },
    { DB_RANGE, "interval", "22015" },
    { DB_RANGE, "date/time", "22007" },
    { DB_RANGE, "datetime", "22008" },
    { DB_RANGE, "date arithmetic", "22008" },
    { DB_RANGE, "chr requires", "22023" },
    { DB_RANGE, "sequence", "22023" },
    { DB_RANGE, "invalid value for parameter", "22023" },
    { DB_NOT_FOUND, "unrecognized configuration parameter", "42704" },
    { DB_RANGE, "array element error", "2202E" },
    { DB_RANGE, "null value in array target", "2200E" },
    { DB_RANGE, "cardinality violation", "21000" },
    { DB_RANGE, "exceeds its maximum cardinality", "2202F" },
    { DB_RANGE, "array data, right truncation", "2202F" },
    { DB_CONSTRAINT, "array data, right truncation", "2202F" },
    { DB_CONSTRAINT, "exceeds its maximum cardinality", "2202F" },
    { DB_RANGE, "increment", "22023" },
    { DB_RANGE, "minvalue", "22023" },
    { DB_RANGE, "precision must be", "22023" },
    { DB_RANGE, "scale must be", "22023" },
    { DB_RANGE, "ordinal outside select list", "42P10" },
    { DB_RANGE, "primary key space exhausted", "2200H" },
    { DB_TYPE, "date_trunc unit", "22023" },
    /* Rules of the language. */
    { DB_TYPE, "grouped or aggregated", "42803" },
    { DB_TYPE, "aggregate input", "42804" },
    { DB_TYPE, "aggregate requires", "42804" },
    { DB_TYPE, "aggregate", "42803" },
    { DB_TYPE, "window", "42P20" },
    { DB_SYNTAX, "unknown sql function", "42883" },
    { DB_SYNTAX, "regular expression", "2201B" },
    { DB_SYNTAX, "similar to pattern", "2201B" },
    { DB_NOT_FOUND, "unknown table", "42P01" },
    { DB_NOT_FOUND, "unknown referenced table", "42P01" },
    { DB_NOT_FOUND, "unknown sequence", "42P01" },
    { DB_NOT_FOUND, "unknown information_schema view", "42P01" },
    { DB_NOT_FOUND, "needs a table or view", "42P01" },
    { DB_NOT_FOUND, "unknown schema", "3F000" },
    { DB_NOT_FOUND, "unknown catalog", "3D000" },
    { DB_NOT_FOUND, "column", "42703" },
    { DB_CONSTRAINT, "column name already exists", "42701" },
    { DB_CONSTRAINT, "duplicate column", "42701" },
    { DB_CONSTRAINT, "table already exists", "42P07" },
    { DB_CONSTRAINT, "table name already exists", "42P07" },
    { DB_CONSTRAINT, "index name already exists", "42P07" },
    { DB_CONSTRAINT, "function already exists", "42723" },
    { DB_CONSTRAINT, "schema already exists", "42P06" },
    { DB_CONSTRAINT, "already exists", "42710" },
    { DB_CONSTRAINT, "duplicate", "42710" },
    { DB_CONSTRAINT, "referenced by a foreign key", "2BP01" },
    { DB_CONSTRAINT, "is used by", "2BP01" },
    { DB_CONSTRAINT, "a foreign key references this", "2BP01" },
    { DB_CONSTRAINT, "is not empty", "2BP01" },
    { DB_CONSTRAINT, "dependent privileges exist", "2BP01" },
    { DB_CONSTRAINT, "dependent role authorizations exist", "2BP01" },
    { DB_CONSTRAINT, "invalid grant operation", "0LP01" },
    { DB_CONSTRAINT, "the role owns a schema", "2BP01" },
    /* A view or trigger on what a RESTRICT drop names: PostgreSQL's
     * dependent objects still exist. */
    { DB_CONSTRAINT, "; use drop ... cascade", "2BP01" },
    { DB_CONSTRAINT, "; use drop column ... cascade", "2BP01" },
    /* A value for a GENERATED ALWAYS identity or a generated column:
     * PostgreSQL's generated_always. */
    { DB_CONSTRAINT, "takes only default", "428C9" },
    { DB_CONSTRAINT, "a role cannot have that name", "42939" },
    { DB_DENIED, "invalid role specification", "0P000" },
    { DB_DENIED, "invalid grantor", "0L000" },
    { DB_STATE, "prepare again", "0A000" },
    { DB_LIMIT, "memory budget exceeded", "53200" },
    { DB_LIMIT, "nest", "54001" },
    { DB_LIMIT, "too deep", "54001" }
};

static const char *defaults(db_status_t code)
{
    switch (code) {
    case DB_OK: case DB_ROW: case DB_DONE: return "00000";
    case DB_NOMEM: return "53200";
    case DB_LIMIT: return "54000";
    case DB_SYNTAX: return "42601";
    case DB_TYPE: return "42804";
    case DB_RANGE: return "22003";
    case DB_NOT_FOUND: return "42704";
    case DB_CONSTRAINT: return "42000";
    case DB_BUSY: return "55006";
    case DB_STATE: return "55000";
    case DB_CANCELLED: return "57014";
    case DB_IO: case DB_IO_UNCERTAIN: return "58030";
    case DB_CORRUPT: case DB_FORMAT: return "XX001";
    case DB_DENIED: return "42501";
    case DB_UNSUPPORTED: return "0A000";
    default: return "XX000";
    }
}

const char *db_status_sqlstate(db_status_t status)
{
    return defaults(status);
}

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

/* Case-insensitive search of a lower-case fragment. */
static int mentions(const char *text, const char *fragment)
{
    size_t i;
    for (; *text; text++) {
        for (i = 0; fragment[i] && lower((unsigned char)text[i]) == fragment[i]; i++) {}
        if (!fragment[i]) return 1;
    }
    return 0;
}

void db_classify_error(db_error_t *e)
{
    const char *state;
    size_t i;
    state = defaults(e->code);
    for (i = 0; i < sizeof(rules) / sizeof(rules[0]); i++) {
        if (rules[i].code != DB_OK && rules[i].code != e->code) continue;
        if (mentions(e->message, rules[i].fragment)) { state = rules[i].state; break; }
    }
    memcpy(e->sqlstate, state, 6);
}

/* An explicit code, such as a SIGNAL statement's. */
db_status_t db_fail_state(db_t *db, const char *sqlstate, db_status_t code, size_t offset, const char *text)
{
    db_fail(db, code, offset, text);
    memcpy(db->error.sqlstate, sqlstate, 5);
    db->error.sqlstate[5] = '\0';
    return code;
}
