#include "internal.h"

#include <stdio.h>
#include <string.h>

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
    { DB_OK, "duplicate key value violates", "23505" },
    { DB_OK, "violates not-null constraint", "23502" },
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
    { DB_RANGE, "square root", "2201F" },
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

/* ---- PostgreSQL's integrity errors ------------------------------------ */

/* The fields beside an error's message: after its NUL, each a tag byte,
 * its text and a NUL; a zero byte where a tag would be ends them. */
static size_t fields_end(const db_error_t *e)
{
    size_t at, n;
    at = strlen(e->message) + 1;
    n = sizeof(e->message);
    while (at < n && e->message[at]) {
        at++;
        while (at < n && e->message[at]) at++;
        at++;
    }
    return at < n ? at : n;
}

/* A field's text, cut to fit the room left (but a name, which must fit
 * whole). */
static void put_field(db_error_t *e, int tag, const char *text, int whole)
{
    size_t at, n, room;
    if (!text || !*text) return;
    at = fields_end(e);
    n = strlen(text);
    if (at + 3 > sizeof(e->message)) return;
    room = sizeof(e->message) - at - 3;
    if (n > room) {
        if (whole) return;
        n = room;
    }
    e->message[at] = (char)tag;
    memcpy(e->message + at + 1, text, n);
    e->message[at + 1 + n] = '\0';
    e->message[at + 2 + n] = '\0';
}

/* A new message for the last error (COPY's line, a routine's name in
 * front), its fields kept where they still fit. */
void db_error_retext(db_t *db, const char *text)
{
    db_error_t *e;
    char kept[sizeof(db->error.message) + 1];
    size_t from, to, n, at;
    e = &db->error;
    from = strlen(e->message) + 1;
    to = fields_end(e);
    n = from < to ? to - from : 0;
    if (n) memcpy(kept, e->message + from, n);
    kept[n] = '\0';
    at = strlen(text);
    if (at > sizeof(e->message) - 1) at = sizeof(e->message) - 1;
    memmove(e->message, text, at);
    e->message[at] = '\0';
    if (at + 1 < sizeof(e->message)) e->message[at + 1] = '\0';
    for (at = 0; at < n && kept[at]; at += strlen(kept + at + 1) + 2)
        put_field(e, kept[at], kept + at + 1, kept[at] != 'D');
}

const char *db_last_error_field(const db_t *db, int field)
{
    const db_error_t *e;
    size_t at, n;
    if (!db) return NULL;
    e = db_last_error(db);
    if (e->code == DB_OK) return NULL;
    at = strlen(e->message) + 1;
    n = sizeof(e->message);
    while (at < n && e->message[at]) {
        if (e->message[at] == field && at + 1 < n) return e->message + at + 1;
        at++;
        while (at < n && e->message[at]) at++;
        at++;
    }
    return NULL;
}

/* The table and its schema ("public" for a name without one). */
static void relation_fields(db_error_t *e, const db_table_t *t)
{
    char schema[64];
    const char *dot;
    put_field(e, 't', db_bare_name(t->name), 1);
    dot = strchr(t->name, '.');
    if (dot && (size_t)(dot - t->name) < sizeof(schema)) {
        memcpy(schema, t->name, (size_t)(dot - t->name));
        schema[dot - t->name] = '\0';
    } else strcpy(schema, "public");
    put_field(e, 's', schema, 1);
}

db_status_t db_violation(db_t *db, const char *sqlstate, const char *message, const char *constraint,
                         const db_table_t *t, const char *column, const char *detail)
{
    db_fail_state(db, sqlstate, DB_CONSTRAINT, 0, message);
    /* The names first, whole; the detail is cut to the room left. */
    put_field(&db->error, 'n', constraint, 1);
    if (t) relation_fields(&db->error, t);
    put_field(&db->error, 'c', column, 1);
    put_field(&db->error, 'D', detail, 0);
    return DB_CONSTRAINT;
}

db_status_t db_fail_detail(db_t *db, const char *sqlstate, db_status_t code, size_t offset, const char *text,
                           const char *detail)
{
    db_fail_state(db, sqlstate, code, offset, text);
    put_field(&db->error, 'D', detail, 0);
    return code;
}

/* A cell as PostgreSQL's output writes it, cut to room - 1 bytes. */
static size_t cell_text(db_t *db, const db_value_t *v, char *out, size_t room)
{
    char buffer[DB_VALUE_TEXT + 8];
    const char *s;
    size_t n;
    s = buffer;
    switch (v->type) {
    case DB_NULL: s = "null"; n = 4; break;
    case DB_BOOLEAN: s = v->u.basic.integer ? "t" : "f"; n = 1; break;
    case DB_INTEGER: case DB_BIGINT: case DB_DECIMAL: n = db_format_number(v, buffer); break;
    case DB_DOUBLE: n = db_format_double(v->u.real, buffer); break;
    default:
        if (v->type == DB_RECORD || db_is_collection(v->type) || v->type == DB_JSONB) {
            /* As PostgreSQL's output writes it, cut to the buffer. */
            n = v->type == DB_RECORD ? db_record_pg_text(&v->u.basic.text, buffer, sizeof(buffer) - 1) :
                v->type == DB_JSONB ? db_jsonb_view_text(&v->u.basic.text, buffer, sizeof(buffer) - 1) :
                db_array_pg_text((int)v->type, &v->u.basic.text, buffer, sizeof(buffer) - 1);
            if (n > sizeof(buffer) - 1) n = sizeof(buffer) - 1;
        } else if (db_is_string(v->type)) {
            s = v->u.basic.text.data;
            n = v->u.basic.text.size;
        } else if (db_is_any_interval(v->type)) n = db_format_interval(v, buffer);
        else if (db_is_temporal(v->type)) n = db_format_reading(db, v, buffer);
        else { s = "..."; n = 3; }
        break;
    }
    if (room == 0) return 0;
    if (n > room - 1) n = room - 1;
    memcpy(out, s, n);
    out[n] = '\0';
    return n;
}

/* Text into out (room bytes) at *n, cut to leave keep bytes and the
 * NUL after it; 0 when not a byte of it fits. */
static int put_part(char *out, size_t room, size_t *n, const char *text, size_t keep)
{
    size_t m;
    if (*n + keep + 1 >= room) return 0;
    m = strlen(text);
    if (m > room - 1 - keep - *n) m = room - 1 - keep - *n;
    memcpy(out + *n, text, m);
    *n += m;
    out[*n] = '\0';
    return 1;
}

void db_key_detail(db_t *db, const db_table_t *t, const size_t *columns, size_t count, const db_value_t *row,
                   const db_value_t *key, char *out, size_t room)
{
    size_t i, n;
    const db_column_t *c;
    char cell[96];
    if (room < 16) { if (room) out[0] = '\0'; return; }
    n = 0;
    put_part(out, room, &n, "Key (", 1);
    for (i = 0; i < count; i++) {
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, columns[i]);
        /* The names whole, or no detail. */
        if ((i && !put_part(out, room, &n, ", ", 4)) || n + strlen(c->name) + 4 >= room) {
            out[0] = '\0';
            return;
        }
        put_part(out, room, &n, c->name, 3);
    }
    put_part(out, room, &n, ")=(", 1);
    for (i = 0; i < count; i++) {
        cell_text(db, row ? &row[columns[i]] : &key[i], cell, sizeof(cell));
        if ((i && !put_part(out, room, &n, ", ", 1)) || !put_part(out, room, &n, cell, 1)) break;
    }
    put_part(out, room, &n, ")", 0);
}

void db_row_detail(db_t *db, const db_table_t *t, const db_value_t *row, char *out, size_t room)
{
    size_t i, n, k;
    const db_column_t *c;
    char cell[96];
    if (room < 32) { if (room) out[0] = '\0'; return; }
    n = 0;
    put_part(out, room, &n, "Failing row contains (", 2);
    for (i = k = 0; i < ds_vec_size((ds_vec_t *)&t->columns); i++) {
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        if (db_hidden_column(c)) continue;
        cell_text(db, &row[i], cell, sizeof(cell));
        if ((k++ && !put_part(out, room, &n, ", ", 2)) || !put_part(out, room, &n, cell, 2)) break;
    }
    put_part(out, room, &n, ").", 0);
}

db_status_t db_key_violation(db_t *db, const db_table_t *t, const char *name, const size_t *columns,
                             size_t count, const db_value_t *row, const db_value_t *key)
{
    char message[160], detail[192];
    sprintf(message, "duplicate key value violates unique constraint \"%.63s\"", name);
    detail[0] = '\0';
    if (t && (row || key)) {
        db_key_detail(db, t, columns, count, row, key, detail, sizeof(detail) - 20);
        if (detail[0]) strcat(detail, " already exists.");
    }
    return db_violation(db, "23505", message, name, t, NULL, detail[0] ? detail : NULL);
}

db_status_t db_duplicated_key(db_t *db, const db_table_t *t, const char *name, const size_t *columns, size_t count,
                              const db_value_t *row)
{
    char message[160], detail[192];
    sprintf(message, "could not create unique index \"%.63s\"", name);
    detail[0] = '\0';
    if (t && row) {
        db_key_detail(db, t, columns, count, row, NULL, detail, sizeof(detail) - 20);
        if (detail[0]) strcat(detail, " is duplicated.");
    }
    return db_violation(db, "23505", message, name, t, NULL, detail[0] ? detail : NULL);
}

db_status_t db_primary_violation(db_t *db, const db_table_t *t, const db_value_t *value)
{
    char name[72];
    db_primary_name(t, name);
    return db_key_violation(db, t, name, &t->primary, 1, NULL, value);
}

void db_violation_relation(db_t *db, const db_table_t *t)
{
    db_error_t *e;
    const char *column, *at;
    char needle[96], message[sizeof(db->error.message) + 96];
    size_t head;
    e = &db->error;
    if (!t || e->code == DB_OK || e->sqlstate[0] != '2' || e->sqlstate[1] != '3') return;
    if (db_last_error_field(db, 't')) return;
    column = db_last_error_field(db, 'c');
    if (!strcmp(e->sqlstate, "23502") && column && strlen(column) < 64) {
        /* null value in column "c" of relation "t" ..., wherever the
         * message has it (after COPY's line, say). */
        sprintf(needle, "null value in column \"%s\"", column);
        at = strstr(e->message, needle);
        if (at && strncmp(at + strlen(needle), " of relation ", 13)) {
            head = (size_t)(at - e->message) + strlen(needle);
            memcpy(message, e->message, head);
            sprintf(message + head, " of relation \"%.63s\"%.*s", db_bare_name(t->name),
                    (int)(sizeof(e->message) - 1), e->message + head);
            if (strlen(message) < sizeof(e->message)) db_error_retext(db, message);
        }
    }
    relation_fields(e, t);
}

db_status_t db_null_rows(db_t *db, const db_table_t *t, const char *column, int domain)
{
    char message[192];
    sprintf(message, "column \"%.63s\" of %s \"%.63s\" contains null values", column, domain ? "table" : "relation",
            db_bare_name(t->name));
    return db_violation(db, "23502", message, NULL, t, column, NULL);
}

db_status_t db_check_rows(db_t *db, const db_table_t *t)
{
    char message[192], name[72];
    const char *n;
    if (db->error.code != DB_CONSTRAINT || strcmp(db->error.sqlstate, "23514")) return db->error.code;
    n = db_last_error_field(db, 'n');
    if (!n || strlen(n) >= sizeof(name)) return db->error.code;
    strcpy(name, n);
    sprintf(message, "check constraint \"%.63s\" of relation \"%.63s\" is violated by some row", name,
            db_bare_name(t->name));
    return db_violation(db, "23514", message, name, t, NULL, NULL);
}

db_status_t db_not_null_row(db_stmt_t *s, const db_table_t *t, const db_value_t *row)
{
    const db_column_t *c;
    char message[208], detail[192];
    size_t i, n;
    n = DB_VSIZE(&t->columns);
    c = (const db_column_t *)DB_VDATA(&t->columns);
    for (i = 0; i < n; i++) {
        /* A generated column's own computation checks it. */
        if (!c[i].not_null || row[i].type != DB_NULL || db_is_generated(t, i)) continue;
        sprintf(message, "null value in column \"%.63s\" of relation \"%.63s\" violates not-null constraint",
                c[i].name, db_bare_name(t->name));
        db_row_detail(s->db, t, row, detail, sizeof(detail));
        return db_violation(s->db, "23502", message, NULL, t, c[i].name, detail);
    }
    return DB_OK;
}
