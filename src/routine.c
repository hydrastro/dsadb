/* SQL-invoked procedures (SQL:2023 Part 2 11.60 and 15.1) with SQL/PSM
 * bodies (Part 4): compound statements, variables, conditions, handlers,
 * cursors, assignment, IF, CASE, LOOP, WHILE, REPEAT, FOR, LEAVE,
 * ITERATE, SIGNAL, RESIGNAL and GET DIAGNOSTICS.
 *
 * A CALL reads the stored text again (sql.c parses it into db_psm_t
 * nodes), gives the routine a frame of variable slots, and runs the
 * nodes. Each node's SQL is prepared when first reached, with the node's
 * scope, so names no column binds become OP_VARIABLE reads of the frame
 * (plan.c). Queries that a loop or a cursor reads while other statements
 * run are read whole first: what they return is fixed when they open. */
#include "internal.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static const db_value_t no_value;

const db_value_t *db_variable(const db_t *db, size_t slot)
{
    if (!db->frame || slot >= db->frame->count) return &no_value;
    return &db->frame->values[slot];
}

/* A condition: what an exception or completion left in the diagnostics
 * area, and for SIGNAL of a condition without an SQLSTATE its name. */
typedef struct condition {
    int active;
    db_status_t code;
    char sqlstate[6];
    char message[192];
    char user[64];
} condition_t;

typedef struct rows {
    db_value_t **row;
    size_t count, width, next;
    int open;
    unsigned long serial;          /* The order it opened in, for result sets. */
    char **names;                  /* A WITH RETURN cursor's column names and types. */
    db_type_t *types;
} rows_t;

typedef struct run {
    db_t *db;
    db_routine_t *r;
    const char *key;               /* The procedure's catalog key. */
    db_frame_t frame;
    rows_t *cursors;
    int checking;                  /* CREATE PROCEDURE: compile, do not run. */
    int control;                   /* 1 LEAVE, 2 ITERATE, 3 an EXIT handler's exit. */
    const db_psm_t *target;
    size_t row_count;
    size_t changed;                /* The rows its statements changed, for a block's own count. */
    condition_t current;
    condition_t stacked[16];
    size_t handling;
    db_psm_t *blocks[64];          /* Blocks being run, innermost last. */
    size_t block_count;
    char user[64];                 /* The condition SIGNAL just raised, if declared without SQLSTATE. */
    db_value_t result;             /* A function's RETURN value. */
    int returned, busy;
    unsigned long opened;          /* Cursors opened so far: their order. */
    db_result_set_t *results;      /* WITH RETURN cursors left open, newest first. */
    /* A table function's rows, as RETURN NEXT and RETURN QUERY give them. */
    db_status_t (*sink)(void *user, const db_value_t *values);
    void *sink_user;
    char keybuf[72];
    db_routine_t routine;          /* What r points to, for a cached function. */
    size_t into_changes;           /* The rows row_into's statement changed. */
    db_stmt_t *scratch;            /* PL/pgSQL's conversions in assignments (assign). */
} run_t;

enum { LEAVING = 1, ITERATING, EXITING, RETURNING };

static db_status_t run_list(run_t *x, db_psm_t *n);
static db_status_t run_statement(run_t *x, db_psm_t *n);

/* ---- frames ------------------------------------------------------------- */

static db_status_t frame_grow(run_t *x, size_t count)
{
    db_value_t *values;
    db_column_t *types;
    if (count <= x->frame.count) return DB_OK;
    values = (db_value_t *)db_calloc(x->db, count, sizeof(*values));
    types = (db_column_t *)db_calloc(x->db, count, sizeof(*types));
    if (!values || !types) {
        db_free(x->db, values);
        db_free(x->db, types);
        return db_alloc_error(x->db);
    }
    if (x->frame.count) {
        memcpy(values, x->frame.values, x->frame.count * sizeof(*values));
        memcpy(types, x->frame.types, x->frame.count * sizeof(*types));
    }
    db_free(x->db, x->frame.values);
    db_free(x->db, x->frame.types);
    x->frame.values = values;
    x->frame.types = types;
    x->frame.count = count;
    return DB_OK;
}

static db_status_t own(db_t *db, const db_value_t *value, db_value_t *out);

/* Store assignment (9.2) to a variable of its declared type; a record's
 * field takes the value as it is. PL/pgSQL converts a value of another
 * type as CAST does (PostgreSQL's assignment casts, else the type's input
 * from the value's text), where store assignment refuses it. */
static db_status_t assign(run_t *x, const db_psm_var_t *v, const db_value_t *value)
{
    db_value_t cell;
    db_status_t status;
    if (value->type == DB_NULL) db_value_clear(&cell);
    else if (v->loop) {
        status = own(x->db, value, &cell);
        if (status != DB_OK) return status;
    } else {
        status = db_copy_cell(x->db, &v->type, value, &cell);
        if (status == DB_TYPE && x->r->plpgsql) {
            db_value_t text;
            db_clear_error(x->db);
            status = x->scratch ? DB_OK : db_statement_new(x->db, &x->scratch);
            /* A row into a variable of a composite type: field by field.
             * A record into another type converts from its text, as the
             * type's input reads it. */
            if (status == DB_OK && value->type == DB_RECORD && v->type.type == DB_RECORD && v->type.domain)
                status = db_record_fill(x->scratch, &v->type, value, &cell);
            else {
                if (status == DB_OK && value->type == DB_RECORD) {
                    status = db_record_text_value(x->scratch, value, &text);
                    value = &text;
                }
                if (status == DB_OK) status = db_convert_value(x->scratch, &v->type, value, &cell);
            }
        }
        if (status != DB_OK) return status;
    }
    db_value_release(x->db, &x->frame.values[v->slot]);
    x->frame.values[v->slot] = cell;
    return DB_OK;
}

/* A value the frame owns, as it is (FOR columns, cursor rows). */
static db_status_t own(db_t *db, const db_value_t *value, db_value_t *out)
{
    *out = *value;
    if (db_is_string(value->type)) {
        out->u.basic.text.data = value->u.basic.text.size ?
            db_copy(db, value->u.basic.text.data, value->u.basic.text.size) : db_copy(db, "", 0);
        if (!out->u.basic.text.data) { db_value_clear(out); return db_alloc_error(db); }
    }
    return DB_OK;
}

static void rows_clear(db_t *db, rows_t *r)
{
    size_t i, j;
    for (i = 0; i < r->count; i++) {
        for (j = 0; j < r->width; j++) db_value_release(db, &r->row[i][j]);
        db_free(db, r->row[i]);
    }
    db_free(db, r->row);
    for (i = 0; r->names && i < r->width; i++) db_free(db, r->names[i]);
    db_free(db, r->names);
    db_free(db, r->types);
    memset(r, 0, sizeof(*r));
}

void db_result_sets_free(db_t *db, db_result_set_t *list)
{
    db_result_set_t *next;
    size_t i, j;
    for (; list; list = next) {
        next = list->next;
        for (i = 0; i < list->count; i++) {
            for (j = 0; j < list->width; j++) db_value_release(db, &list->rows[i][j]);
            db_free(db, list->rows[i]);
        }
        db_free(db, list->rows);
        for (i = 0; list->names && i < list->width; i++) db_free(db, list->names[i]);
        db_free(db, list->names);
        db_free(db, list->types);
        db_free(db, list);
    }
}

/* A WITH RETURN cursor open as its block ends: what the procedure has not
 * fetched of it becomes a result set, in the run's list. */
static db_status_t keep_result(db_t *db, rows_t *r, db_result_set_t **list)
{
    db_result_set_t *rs;
    size_t i, j;
    rs = (db_result_set_t *)db_calloc(db, 1, sizeof(*rs));
    if (!rs) return db_alloc_error(db);
    rs->width = r->width;
    rs->serial = r->serial;
    rs->names = r->names;
    rs->types = r->types;
    r->names = NULL;
    r->types = NULL;
    rs->count = r->count - r->next;
    rs->rows = (db_value_t **)db_calloc(db, rs->count ? rs->count : 1, sizeof(*rs->rows));
    if (!rs->rows) {
        rs->count = 0;
        db_result_sets_free(db, rs);
        return db_alloc_error(db);
    }
    for (i = 0; i < r->count; i++) {
        if (i >= r->next) { rs->rows[i - r->next] = r->row[i]; continue; }
        for (j = 0; j < r->width; j++) db_value_release(db, &r->row[i][j]);
        db_free(db, r->row[i]);
    }
    db_free(db, r->row);
    memset(r, 0, sizeof(*r));
    rs->next = *list;
    *list = rs;
    return DB_OK;
}

/* ---- conditions --------------------------------------------------------- */

static void capture(run_t *x, condition_t *c)
{
    memset(c, 0, sizeof(*c));
    c->active = 1;
    c->code = x->db->error.code;
    memcpy(c->sqlstate, x->db->error.sqlstate, 6);
    if (!c->sqlstate[0]) strcpy(c->sqlstate, "HY000");
    strcpy(c->message, x->db->error.message);
}

static int completion(const char *sqlstate)
{
    return !strncmp(sqlstate, "01", 2) || !strncmp(sqlstate, "02", 2);
}

/* 2 when handler h names the condition, 1 when its class, 0 when not. */
static int handles(const db_psm_t *h, const condition_t *c)
{
    size_t i;
    int best;
    best = 0;
    for (i = 0; i < h->condition_count; i++) {
        const char *v;
        v = h->conditions[i];
        if (!strcmp(v, "E")) { if (!completion(c->sqlstate) && best < 1) best = 1; }
        else if (!strcmp(v, "W")) { if (!strncmp(c->sqlstate, "01", 2) && best < 1) best = 1; }
        else if (!strcmp(v, "N")) { if (!strncmp(c->sqlstate, "02", 2) && best < 1) best = 1; }
        else if (v[0] == ':') { if (c->user[0] && !strcmp(v + 1, c->user)) best = 2; }
        else if (!strcmp(v, c->sqlstate) && !c->user[0]) best = 2;
    }
    return best;
}

/* An exception or completion condition from the statement running: the
 * most appropriate handler of the innermost block that has one runs, in
 * that block's context; CONTINUE goes on after the statement, EXIT leaves
 * the block, UNDO undoes it first. Without one an exception goes up and a
 * completion condition is noted. */
static db_status_t raise(run_t *x, db_status_t status)
{
    condition_t c;
    db_psm_t *block, *h, *best, *saved[64];
    size_t b, i, saved_count;
    int score, best_score;
    db_t *db;
    db = x->db;
    if (status == DB_NOMEM || status == DB_CANCELLED || status == DB_CORRUPT || status == DB_IO) return status;
    capture(x, &c);
    strcpy(c.user, x->user);
    x->user[0] = '\0';
    x->current = c;
    best = NULL;
    block = NULL;
    best_score = 0;
    for (b = x->block_count; b-- > 0;) {
        block = x->blocks[b];
        for (h = block->body; h && (h->kind == PSM_VARIABLE || h->kind == PSM_CONDITION || h->kind == PSM_CURSOR ||
             h->kind == PSM_HANDLER); h = h->next) {
            if (h->kind != PSM_HANDLER) continue;
            score = handles(h, &c);
            if (score > best_score) { best = h; best_score = score; }
        }
        if (best) break;
    }
    if (!best) {
        if (completion(c.sqlstate) && status != DB_OK) {
            db_clear_error(db);
            return DB_OK;
        }
        return status;
    }
    db_clear_error(db);
    if (best->flag == 3) db_undo_to(db, block->mark);
    if (x->handling == sizeof(x->stacked) / sizeof(*x->stacked))
        return db_fail(db, DB_LIMIT, 0, "handlers nest too deeply");
    x->stacked[x->handling++] = c;
    /* The handler runs in its block's context: the blocks inside are not
     * active, nor are the block's own handlers. */
    saved_count = x->block_count - b;
    for (i = 0; i < saved_count; i++) saved[i] = x->blocks[b + i];
    x->block_count = b;
    status = run_statement(x, best->body);
    for (i = 0; i < saved_count; i++) x->blocks[b + i] = saved[i];
    x->block_count = b + saved_count;
    x->handling--;
    if (status != DB_OK) return status;
    if (x->control) return DB_OK;
    if (best->flag != 1) {
        x->control = EXITING;
        x->target = block;
    }
    return DB_OK;
}

static db_status_t fail_state(run_t *x, const char *sqlstate, db_status_t code, const char *message)
{
    return db_fail_state(x->db, sqlstate, code, 0, message);
}

/* ---- compiling ---------------------------------------------------------- */

static char *text_of(run_t *x, const char *prefix, size_t start, size_t end, const char *middle,
                     size_t start2, size_t end2, const char *suffix)
{
    char *sql;
    size_t a, b, n;
    a = end - start;
    b = end2 - start2;
    n = strlen(prefix) + a + strlen(middle) + b + strlen(suffix);
    sql = (char *)db_alloc(x->db, n + 1);
    if (!sql) return NULL;
    strcpy(sql, prefix);
    memcpy(sql + strlen(prefix), x->r->text + start, a);
    sql[strlen(prefix) + a] = '\0';
    strcat(sql, middle);
    n = strlen(sql);
    memcpy(sql + n, x->r->text + start2, b);
    sql[n + b] = '\0';
    strcat(sql, suffix);
    return sql;
}

static db_status_t prepare_text(run_t *x, const db_psm_var_t *scope, char *sql, db_stmt_t **out)
{
    db_scope_t saved;
    db_status_t status;
    if (!sql) return db_alloc_error(x->db);
    /* A block's names resolve as its caller's; a routine's in its schema. */
    if (x->key) db_scope_enter(x->db, &saved, x->key);
    status = db_prepare_scoped(x->db, sql, scope, out);
    if (x->key) db_scope_leave(x->db, &saved);
    db_free(x->db, sql);
    return status;
}

static int starts_word(const char *text, const char *word)
{
    size_t i;
    for (i = 0; word[i]; i++) {
        int ch;
        ch = (unsigned char)text[i];
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        if (ch != word[i]) return 0;
    }
    return !((text[i] >= 'a' && text[i] <= 'z') || (text[i] >= 'A' && text[i] <= 'Z') || text[i] == '_' ||
             (text[i] >= '0' && text[i] <= '9'));
}

static int starts_word(const char *text, const char *word);
static int changes_data(const db_stmt_t *s);

/* What the routine's SQL-data access indication allows (11.60). */
static db_status_t access_check(run_t *x, const db_stmt_t *s, int reads);

static int changes_data(const db_stmt_t *s)
{
    /* SQL-schema statements too: they need MODIFIES SQL DATA (T651). */
    return s->kind == ST_INSERT || s->kind == ST_UPDATE || s->kind == ST_DELETE || s->kind == ST_MERGE ||
           s->kind == ST_TRUNCATE || s->kind == ST_CREATE || s->kind == ST_DROP || s->kind == ST_RENAME_TABLE ||
           s->kind == ST_RENAME_COLUMN || s->kind == ST_ADD_COLUMN || s->kind == ST_DROP_COLUMN ||
           s->kind == ST_ALTER_COLUMN || s->kind == ST_ALTER_SEQUENCE || s->kind == ST_ADD_CONSTRAINT ||
           s->kind == ST_DROP_CONSTRAINT || s->kind == ST_CREATE_INDEX || s->kind == ST_DROP_INDEX ||
           s->kind == ST_AUTHORIZATION;
}

/* Whether a function may change data: one that says MODIFIES SQL DATA,
 * or PostgreSQL's VOLATILE function (its default, which CREATE FUNCTION
 * in its form writes, and a PL/pgSQL function's that says nothing). As
 * SQL has it, one that says neither changes no data; a STABLE or
 * IMMUTABLE one fails as the change runs, as in PostgreSQL. */
int db_routine_writes(const char *access, int volatility, int plpgsql, int deterministic)
{
    if (access) return !strcmp(access, "MODIFIES SQL DATA");
    return volatility == DB_VOLATILE || (plpgsql && !volatility && !deterministic);
}

static int function_writes(const db_routine_t *r)
{
    return db_routine_writes(r->access, r->volatility, r->plpgsql, r->deterministic);
}

/* What the routine's SQL-data access indication allows (11.60). */
static db_status_t access_check(run_t *x, const db_stmt_t *s, int reads)
{
    const char *access;
    access = x->r->access;
    if (x->r->function && changes_data(s) && !function_writes(x->r) && x->r->volatility != DB_STABLE &&
        x->r->volatility != DB_IMMUTABLE)
        return fail_state(x, "2F002", DB_STATE, "modifying SQL-data not permitted: a function that does not say "
                          "MODIFIES SQL DATA changes no data");
    if (!access || !strcmp(access, "MODIFIES SQL DATA")) return DB_OK;
    if (changes_data(s)) return fail_state(x, "2F002", DB_STATE, "modifying SQL-data not permitted");
    if (reads && strcmp(access, "READS SQL DATA") && (s->table || s->sources || ds_vec_size(&s->joins)))
        return fail_state(x, "2F004", DB_STATE, "reading SQL-data not permitted");
    return DB_OK;
}

/* What a routine entered now may not run (db_frame_t.refuses), caller
 * the frame it is entered from: a function, by its access and volatility
 * and by whether a statement changing data calls it (whose changes are
 * under way: db_t.changing); a procedure, what its caller may not. */
static int frame_refuses(const run_t *x, const db_frame_t *caller)
{
    const db_routine_t *r;
    r = x->r;
    if (!r->function) return caller ? caller->refuses : 0;
    if (!function_writes(r))
        return r->volatility == DB_STABLE || r->volatility == DB_IMMUTABLE ? DB_FRAME_NONVOLATILE : DB_FRAME_READS;
    /* Below a change under way, what it allows; called as a statement
     * changes the schema, no change of data. */
    if (caller && (caller->refuses == DB_FRAME_BEFORE || caller->refuses == DB_FRAME_DURING ||
                   caller->refuses == DB_FRAME_SCHEMA || caller->refuses == DB_FRAME_LEFTOVERS))
        return caller->refuses;
    return x->db->changing ? DB_FRAME_SCHEMA : 0;
}

/* A change of rows: what a BEFORE trigger, or a function a change of rows
 * calls, may run (the tables held aside: check_execution). */
static int changes_rows(const db_stmt_t *s)
{
    return s->kind == ST_INSERT || s->kind == ST_UPDATE || s->kind == ST_DELETE || s->kind == ST_MERGE ||
           s->kind == ST_TRUNCATE;
}

/* The statement's name in PostgreSQL's message. */
static const char *command_name(const db_stmt_t *s)
{
    switch (s->kind) {
    case ST_INSERT: return "INSERT";
    case ST_UPDATE: return "UPDATE";
    case ST_DELETE: return "DELETE";
    case ST_MERGE: return "MERGE";
    case ST_TRUNCATE: return "TRUNCATE TABLE";
    case ST_CALL: return "CALL";
    case ST_SELECT: return "SELECT FOR UPDATE";
    case ST_CREATE: return "CREATE";
    case ST_DROP: return "DROP";
    case ST_CREATE_INDEX: return "CREATE INDEX";
    case ST_DROP_INDEX: return "DROP INDEX";
    case ST_ALTER_SEQUENCE: return "ALTER SEQUENCE";
    case ST_AUTHORIZATION: return "GRANT";
    default: return "ALTER TABLE";
    }
}

db_status_t db_routine_allows(db_stmt_t *s)
{
    db_t *db;
    char message[96];
    int refuses;
    db = s->db;
    refuses = db->frame ? db->frame->refuses : 0;
    if (refuses == DB_FRAME_NONVOLATILE) {
        /* PostgreSQL's read-only command: a query that locks no row. */
        if (s->kind == ST_SELECT ? !s->lock_mode : !changes_data(s) && s->kind != ST_CALL) return DB_OK;
        sprintf(message, "%s is not allowed in a non-volatile function", command_name(s));
        return db_fail_state(db, "0A000", DB_STATE, 0, message);
    }
    if (!refuses || !changes_data(s)) return DB_OK;
    /* PostgreSQL's BEFORE trigger, and a function a change of rows calls,
     * may change data: rows of other tables here, as the change waits. */
    if ((refuses == DB_FRAME_BEFORE || refuses == DB_FRAME_DURING) && changes_rows(s)) return DB_OK;
    if (refuses == DB_FRAME_BEFORE)
        return db_fail_state(db, "0A000", DB_STATE, 0, "a BEFORE trigger cannot change the schema (an AFTER trigger "
                             "can)");
    if (refuses == DB_FRAME_DURING)
        return db_fail_state(db, "0A000", DB_STATE, 0, "a function cannot change the schema while the statement "
                             "that calls it changes rows");
    if (refuses == DB_FRAME_READS)
        return db_fail_state(db, "2F002", DB_STATE, 0, "modifying SQL-data not permitted: a function that does not "
                             "say MODIFIES SQL DATA changes no data");
    if (refuses == DB_FRAME_LEFTOVERS)
        return db_fail_state(db, "0A000", DB_STATE, 0, "the BEFORE triggers of FOR PORTION OF's leftover rows "
                             "cannot change data");
    return db_fail_state(db, "0A000", DB_STATE, 0, "a function cannot change data while the statement that calls it "
                         "changes the schema (call it from a statement of its own)");
}

/* RETURN NEXT r, where r names an enclosing FOR r AS query loop or a
 * record: that node, whose row it returns; NULL for values. */
static db_psm_t *loop_named(run_t *x, const db_psm_t *n)
{
    const db_psm_var_t *v;
    const char *t;
    char name[64];
    size_t i, k;
    t = x->r->text;
    for (i = n->start; i < n->end && isspace((unsigned char)t[i]); i++) {}
    k = 0;
    if (i < n->end && t[i] == '"') {
        for (i++; i < n->end && t[i] != '"' && k < sizeof(name) - 1; i++) name[k++] = t[i];
        if (i == n->end) return NULL;
        i++;
    } else
        for (; i < n->end && (isalnum((unsigned char)t[i]) || t[i] == '_') && k < sizeof(name) - 1; i++)
            name[k++] = (char)tolower((unsigned char)t[i]);
    name[k] = '\0';
    while (i < n->end && isspace((unsigned char)t[i])) i++;
    if (!k || i != n->end) return NULL;
    for (v = n->scope; v; v = v->outer)
        if (v->loop && (v->loop->kind == PSM_FOR || v->loop->kind == PSM_VARIABLE) && !strcmp(v->label, name))
            return v->loop;
    return NULL;
}

/* ---- records ------------------------------------------------------------ */

/* DECLARE r RECORD: r stands for the columns of the row it last took, as
 * the statement names and types them, kept in its node (columns; number
 * the fields there is room for). Once a compiled statement reads r.field
 * (flag, plan.c), r takes rows of those columns only, as the statements
 * were compiled for them; before, a row of other columns reshapes it. */
static int is_record(const db_psm_var_t *v)
{
    return v && v->loop && v->loop->kind == PSM_VARIABLE && !v->name[0];
}

static const char *field_name(const db_stmt_t *s, size_t i)
{
    const char *name;
    name = db_column_name(s, i);
    return name ? name : "?column?";
}

static db_status_t shape_record(run_t *x, const db_psm_var_t *record, db_stmt_t *s, size_t from, size_t width)
{
    db_psm_t *r;
    db_psm_var_t *columns;
    db_status_t status;
    char why[200];
    size_t i, first;
    r = record->loop;
    if (r->columns) {
        int same;
        same = r->column_count == width;
        for (i = 0; same && i < width; i++)
            same = !strcmp(r->columns[i].name, field_name(s, from + i)) &&
                   (int)r->columns[i].type.type == (int)db_column_type(s, from + i);
        if (same) return DB_OK;
        if (r->flag) {
            sprintf(why, "record \"%.60s\" takes rows of one type here: it is read as another row's", record->label);
            return db_fail_state(x->db, "0A000", DB_UNSUPPORTED, 0, why);
        }
    }
    for (i = 0; i < width; i++)
        if (strlen(field_name(s, from + i)) > 63) return db_fail(x->db, DB_LIMIT, 0, "identifier too long");
    columns = r->columns;
    first = 0;
    if (!columns || width > r->number) {
        /* Room for the fields: new slots; a reshaped record's old ones are
         * left. */
        columns = (db_psm_var_t *)db_arena_alloc(x->r->owner, (width + 1) * sizeof(*columns));
        if (!columns) return db_alloc_error(x->db);
        status = frame_grow(x, x->frame.count + width);
        if (status != DB_OK) return status;
        first = x->frame.count - width;
        r->number = width;
    } else first = columns[0].slot;
    for (i = 0; i < width; i++) {
        db_psm_var_t *v;
        v = &columns[i];
        memset(v, 0, sizeof(*v));
        strcpy(v->name, field_name(s, from + i));
        strcpy(v->label, record->label);
        v->type.name = v->name;
        v->type.type = db_column_type(s, from + i);
        v->type.char_limit = -1;
        v->loop = r;
        v->slot = first + i;
        x->frame.types[v->slot] = v->type;
    }
    r->columns = columns;
    r->column_count = width;
    return DB_OK;
}

/* The targets a row of s fills: n's, a record among them standing for its
 * fields, as many columns as the others leave; room holds them then. */
static db_status_t into_targets(run_t *x, db_psm_t *n, db_stmt_t *s, db_psm_var_t **room,
                                db_psm_var_t ***out, size_t *out_count)
{
    size_t i, j, k, at, width, fields;
    db_status_t status;
    at = n->target_count;
    for (i = 0; i < n->target_count; i++)
        if (is_record(n->targets[i])) {
            if (at < n->target_count) return db_fail(x->db, DB_SYNTAX, 0, "a row goes into one record");
            at = i;
        }
    *out = n->targets;
    *out_count = n->target_count;
    if (at == n->target_count) return DB_OK;
    width = db_column_count(s);
    if (width > DB_MAX_COLUMNS) return db_fail(x->db, DB_LIMIT, 0, "too many columns");
    if (width + 1 < n->target_count) return db_fail(x->db, DB_SYNTAX, 0, "INTO needs one variable per column");
    fields = width + 1 - n->target_count;
    status = shape_record(x, n->targets[at], s, at, fields);
    if (status != DB_OK) return status;
    for (i = j = 0; i < n->target_count; i++) {
        if (i != at) room[j++] = n->targets[i];
        else for (k = 0; k < fields; k++) room[j++] = &n->targets[at]->loop->columns[k];
    }
    *out = room;
    *out_count = j;
    return DB_OK;
}

/* A node's statement, prepared the first time it runs. */
static db_status_t prepare_node(run_t *x, db_psm_t *n)
{
    db_stmt_t *s;
    db_status_t status;
    db_psm_var_t *room[DB_MAX_COLUMNS + 1], **targets;
    size_t i, k, branches, count;
    char *sql;
    if (n->stmt) return DB_OK;
    switch (n->kind) {
    case PSM_SQL:
        status = prepare_text(x, n->scope, text_of(x, "", n->start, n->end, "", 0, 0, ""), &n->stmt);
        if (status == DB_OK && db_column_count(n->stmt))
            status = db_fail(x->db, DB_SYNTAX, 0, "a query in a routine needs INTO or a cursor");
        if (status == DB_OK) status = access_check(x, n->stmt, 1);
        return status;
    case PSM_SET:
        if (n->flag) {
            /* SET (a, b) = (row): the row's values, or its query's. */
            const char *t;
            t = x->r->text + n->start;
            while (*t == ' ' || *t == '\t' || *t == '\n' || *t == '\r' || *t == '(') t++;
            sql = starts_word(t, "select") || starts_word(t, "with") || starts_word(t, "values") ?
                  text_of(x, "", n->start, n->end, "", 0, 0, "") :
                  text_of(x, "SELECT ", n->start, n->end, "", 0, 0, "");
        } else sql = text_of(x, "SELECT (", n->start, n->end, ")", 0, 0, "");
        status = prepare_text(x, n->scope, sql, &n->stmt);
        count = n->target_count;
        if (status == DB_OK && n->flag) status = into_targets(x, n, n->stmt, room, &targets, &count);
        /* PL/pgSQL's SELECT INTO: a target past the row's values is NULL,
         * a value past the targets unused (row_into). */
        if (status == DB_OK && db_column_count(n->stmt) != count && !(n->flag && x->r->plpgsql))
            status = db_fail(x->db, DB_SYNTAX, 0, "SET needs one value per variable");
        if (status == DB_OK) status = access_check(x, n->stmt, 1);
        return status;
    case PSM_VARIABLE:
        if (n->start == n->end) return DB_OK;
        return prepare_text(x, n->scope, text_of(x, "SELECT (", n->start, n->end, ")", 0, 0, ""), &n->stmt);
    case PSM_EXECUTE:
        /* The statement's text: run per execution by run_dynamic; USING's
         * values as one row. */
        status = prepare_text(x, n->scope, text_of(x, "SELECT (", n->start, n->end, ")", 0, 0, ""), &n->stmt);
        if (status == DB_OK && n->end2 > n->start2)
            status = prepare_text(x, n->scope, text_of(x, "SELECT ", n->start2, n->end2, "", 0, 0, ""), &n->using);
        return status;
    case PSM_RETURN:
        if (x->r->table) return DB_OK;
        status = prepare_text(x, n->scope, text_of(x, "SELECT (", n->start, n->end, ")", 0, 0, ""), &n->stmt);
        if (status == DB_OK) {
            int type;
            type = ((db_projection_t *)ds_vec_at(&n->stmt->projections, 0))->program->type;
            if (type != DB_NULL && type != DB_UNKNOWN && !db_can_store_type(type, x->r->returns.type) &&
                x->r->plpgsql && db_valid_column_type(x->r->returns.type)) {
                /* PL/pgSQL's RETURN casts its value to the function's
                 * type, as an assignment does. */
                char cast[300];
                strcpy(cast, ") AS ");
                db_column_type_sql(&x->r->returns, cast + 5);
                strcat(cast, ")");
                db_finalize(n->stmt);
                n->stmt = NULL;
                status = prepare_text(x, n->scope, text_of(x, "SELECT CAST((", n->start, n->end, cast, 0, 0, ""),
                                      &n->stmt);
            } else if (type != DB_NULL && type != DB_UNKNOWN && !db_can_store_type(type, x->r->returns.type))
                status = db_fail(x->db, DB_TYPE, 0, "RETURN value type differs from the function's");
        }
        if (status == DB_OK) status = access_check(x, n->stmt, 1);
        return status;
    case PSM_RETURN_NEXT: case PSM_RETURN_QUERY:
        /* A row of the table's columns: the values given, a FOR loop's
         * row, or a query's. */
        if (n->kind == PSM_RETURN_NEXT && n->start == n->end) return DB_OK;
        if (n->kind == PSM_RETURN_NEXT && (n->target = loop_named(x, n)) != NULL) {
            status = prepare_node(x, n->target);
            if (status == DB_OK && n->target->kind == PSM_VARIABLE && !n->target->columns) {
                char why[120];
                sprintf(why, "record \"%.60s\" is not assigned yet", n->target->label);
                n->target = NULL;
                return db_fail_state(x->db, "55000", DB_STATE, 0, why);
            }
            if (n->target->kind == PSM_VARIABLE) n->target->flag = 1;
            if (status == DB_OK && n->target->column_count != x->r->table_count)
                status = db_fail(x->db, DB_SYNTAX, 0, "RETURN NEXT needs one value per column of the function's table");
            for (i = 0; status == DB_OK && i < x->r->table_count; i++) {
                int type;
                type = (int)n->target->columns[i].type.type;
                if (type != DB_NULL && type != DB_UNKNOWN && !db_can_store_type(type, x->r->table_types[i].type))
                    status = db_fail(x->db, DB_TYPE, 0, "a returned row's type differs from the function's table");
            }
            return status;
        }
        status = prepare_text(x, n->scope, text_of(x, n->kind == PSM_RETURN_NEXT ? "SELECT " : "", n->start, n->end,
                                                   "", 0, 0, ""), &n->stmt);
        if (status == DB_OK && (n->stmt->kind != ST_SELECT || db_column_count(n->stmt) != x->r->table_count))
            status = db_fail(x->db, DB_SYNTAX, 0, n->kind == PSM_RETURN_NEXT ?
                             "RETURN NEXT needs one value per column of the function's table" :
                             "RETURN QUERY needs a query of one column per column of the function's table");
        for (i = 0; status == DB_OK && i < x->r->table_count; i++) {
            int type;
            type = ((db_projection_t *)ds_vec_at(&n->stmt->projections, i))->program->type;
            if (type != DB_NULL && type != DB_UNKNOWN && !db_can_store_type(type, x->r->table_types[i].type))
                status = db_fail(x->db, DB_TYPE, 0, "a returned row's type differs from the function's table");
        }
        if (status == DB_OK) status = access_check(x, n->stmt, 1);
        return status;
    case PSM_SIGNAL: case PSM_RESIGNAL:
        if (n->start == n->end) return DB_OK;
        return prepare_text(x, n->scope, text_of(x, "SELECT CAST((", n->start, n->end, ") AS VARCHAR(180))", 0, 0, ""),
                            &n->stmt);
    case PSM_SELECT_INTO:
        status = prepare_text(x, n->scope, text_of(x, "", n->start, n->end, " ", n->start2, n->end2, ""), &n->stmt);
        count = n->target_count;
        if (status == DB_OK) status = into_targets(x, n, n->stmt, room, &targets, &count);
        if (status == DB_OK && ((n->stmt->kind != ST_SELECT && !n->stmt->returning) ||
                                db_column_count(n->stmt) != count))
            status = db_fail(x->db, DB_SYNTAX, 0, "INTO needs one variable per column");
        if (status == DB_OK) status = access_check(x, n->stmt, 1);
        return status;
    case PSM_CURSOR: case PSM_FOR:
        status = prepare_text(x, n->scope, text_of(x, "", n->start, n->end, "", 0, 0, ""), &n->stmt);
        if (status == DB_OK && n->stmt->kind != ST_SELECT)
            status = db_fail(x->db, DB_SYNTAX, 0, "a cursor needs a query");
        if (status == DB_OK) status = access_check(x, n->stmt, 1);
        if (status != DB_OK || n->kind != PSM_FOR) return status;
        /* The loop's columns are variables of its body. */
        s = n->stmt;
        n->column_count = db_column_count(s);
        n->columns = (db_psm_var_t *)db_arena_alloc(x->r->owner, (n->column_count + 1) * sizeof(db_psm_var_t));
        if (!n->columns) return db_alloc_error(x->db);
        status = frame_grow(x, x->frame.count + n->column_count);
        for (i = 0; status == DB_OK && i < n->column_count; i++) {
            db_projection_t *projection;
            db_psm_var_t *v;
            v = &n->columns[i];
            memset(v, 0, sizeof(*v));
            projection = (db_projection_t *)ds_vec_at(&s->projections, i);
            if (strlen(projection->name) > 63) return db_fail(x->db, DB_LIMIT, 0, "identifier too long");
            strcpy(v->name, projection->name);
            v->type.name = v->name;
            v->type.type = (db_type_t)projection->program->type;
            v->type.char_limit = -1;
            v->slot = x->frame.count - n->column_count + i;
            x->frame.types[v->slot] = v->type;
        }
        return status;
    case PSM_IF: case PSM_CASE: case PSM_WHILE: case PSM_REPEAT:
        /* One selector: CASE WHEN ... THEN 1 ... ELSE 0 END, evaluated once. */
        branches = n->kind == PSM_IF || n->kind == PSM_CASE ? n->branch_count : 1;
        {
            size_t size;
            char number[48];
            size = 64 + (n->kind == PSM_CASE && n->flag ? n->end - n->start : 0);
            for (i = 0; i < branches; i++)
                size += 48 + (n->spans ? n->spans[2 * i + 1] - n->spans[2 * i] : n->end - n->start);
            sql = (char *)db_alloc(x->db, size);
            if (!sql) return db_alloc_error(x->db);
            strcpy(sql, "SELECT CASE ");
            if (n->kind == PSM_CASE && n->flag) {
                k = strlen(sql);
                sql[k++] = '(';
                memcpy(sql + k, x->r->text + n->start, n->end - n->start);
                k += n->end - n->start;
                sql[k++] = ')';
                sql[k++] = ' ';
                sql[k] = '\0';
            }
            for (i = 0; i < branches; i++) {
                size_t a, b;
                a = n->spans ? n->spans[2 * i] : n->start;
                b = n->spans ? n->spans[2 * i + 1] : n->end;
                strcat(sql, n->kind == PSM_CASE && n->flag ? "WHEN " : "WHEN (");
                k = strlen(sql);
                memcpy(sql + k, x->r->text + a, b - a);
                sql[k + b - a] = '\0';
                sprintf(number, "%s THEN %lu ", n->kind == PSM_CASE && n->flag ? "" : ")", (unsigned long)i + 1);
                strcat(sql, number);
            }
            strcat(sql, "ELSE 0 END");
        }
        status = prepare_text(x, n->scope, sql, &n->stmt);
        if (status == DB_OK && n->stmt->kind != ST_SELECT) status = db_fail(x->db, DB_SYNTAX, 0, "invalid condition");
        return status;
    case PSM_CALL:
        status = prepare_text(x, n->scope, text_of(x, "", n->start, n->end, "", 0, 0, ""), &n->stmt);
        if (status != DB_OK) return status;
        s = n->stmt;
        for (i = 0; i < db_column_count(s); i++)
            if (!n->targets[s->call_outs[i]])
                return db_fail(x->db, DB_SYNTAX, 0, "an OUT or INOUT argument must be a variable");
        if (x->r->access && strcmp(x->r->access, "MODIFIES SQL DATA") && s->call_access > 0) {
            static const char *const order[] = {"NO SQL", "CONTAINS SQL", "READS SQL DATA", "MODIFIES SQL DATA"};
            int mine, theirs;
            for (mine = 0; mine < 3 && strcmp(order[mine], x->r->access); mine++) {}
            theirs = s->call_access - 1;
            if (theirs > mine)
                return fail_state(x, theirs == 3 ? "2F002" : "2F004", DB_STATE,
                                  theirs == 3 ? "modifying SQL-data not permitted" : "reading SQL-data not permitted");
        }
        return DB_OK;
    default:
        return DB_OK;
    }
}

/* Run a prepared query to its first row: DB_ROW with the row's batch,
 * DB_DONE without one. */
static db_status_t first_row(db_stmt_t *s, const db_batch_t **batch)
{
    db_status_t status;
    status = db_raw_bits(s, DB_RAW_REALS | DB_RAW_VALUES);
    if (status == DB_OK) status = db_execute(s);
    if (status != DB_OK) return status;
    do status = db_next(s, batch);
    while (status == DB_ROW && !(*batch)->row_count);
    return status;
}

static db_status_t single_value(run_t *x, db_stmt_t *s, db_value_t *out)
{
    const db_batch_t *batch;
    db_value_t value;
    db_status_t status;
    db_value_clear(out);
    status = first_row(s, &batch);
    if (status == DB_ROW) {
        status = db_vector_cell(x->db, &batch->columns[0], 0, &value);
        if (status == DB_OK) status = own(x->db, &value, out);
    } else if (status == DB_DONE) status = DB_OK;
    db_reset(s);
    return status;
}

/* The query's one row into targets: none leaves them and raises no data,
 * more than one fails (14.7, 9.1). With empty_is_null none sets them to
 * NULL; 2 is a data change's RETURNING ... INTO, as PostgreSQL's; 3 is
 * EXECUTE ... INTO, the first of any rows, ROW_COUNT 2 for more. */
static db_status_t row_into(run_t *x, db_stmt_t *s, db_psm_var_t **targets, size_t count, int empty_is_null)
{
    const db_batch_t *batch;
    db_value_t value;
    db_status_t status;
    size_t i, rows;
    status = first_row(s, &batch);
    x->into_changes = db_changes(s);
    if (status == DB_DONE) {
        db_reset(s);
        if (empty_is_null == 3) x->row_count = 0;
        if (!empty_is_null) {
            x->row_count = 0;
            return fail_state(x, "02000", DB_NOT_FOUND, "no data");
        }
        db_value_clear(&value);
        for (i = 0; i < count; i++) {
            status = assign(x, targets[i], &value);
            if (status != DB_OK) return status;
        }
        return DB_OK;
    }
    if (status != DB_ROW) { db_reset(s); return status; }
    rows = batch->row_count;
    if (rows == 1) {
        const db_batch_t *more;
        db_status_t next;
        /* Values of the first batch stay readable until the next one. A
         * target past the row's values (PL/pgSQL's) is NULL. */
        for (i = 0; i < count; i++) {
            db_value_clear(&value);
            status = i < batch->column_count ? db_vector_cell(x->db, &batch->columns[i], 0, &value) : DB_OK;
            if (status == DB_OK) status = assign(x, targets[i], &value);
            if (status != DB_OK) { db_reset(s); return status; }
        }
        do next = db_next(s, &more);
        while (next == DB_ROW && !more->row_count);
        if (next == DB_ROW) rows = 2;
        else if (next != DB_DONE) { db_reset(s); return next; }
    } else if (empty_is_null == 3) {
        for (i = 0; i < count; i++) {
            db_value_clear(&value);
            status = i < batch->column_count ? db_vector_cell(x->db, &batch->columns[i], 0, &value) : DB_OK;
            if (status == DB_OK) status = assign(x, targets[i], &value);
            if (status != DB_OK) { db_reset(s); return status; }
        }
    }
    x->into_changes = db_changes(s);
    db_reset(s);
    if (empty_is_null == 3) {
        x->row_count = rows > 1 ? 2 : 1;
        return DB_OK;
    }
    /* A change's RETURNING (empty_is_null 2): PostgreSQL's too_many_rows. */
    if (rows > 1 && empty_is_null == 2)
        return fail_state(x, "P0003", DB_CONSTRAINT, "query returned more than one row");
    if (rows > 1) return fail_state(x, "21000", DB_CONSTRAINT, "cardinality violation: more than one row for INTO");
    x->row_count = 1;
    return DB_OK;
}

/* A cursor's or FOR loop's rows, read whole when it opens. */
static db_status_t read_rows(run_t *x, db_stmt_t *s, rows_t *r)
{
    const db_batch_t *batch;
    db_value_t value, **grown;
    db_status_t status;
    size_t i, j, capacity;
    rows_clear(x->db, r);
    r->width = db_column_count(s);
    capacity = 0;
    status = db_raw_bits(s, DB_RAW_REALS | DB_RAW_VALUES);
    if (status == DB_OK) status = db_execute(s);
    while (status == DB_OK) {
        status = db_next(s, &batch);
        if (status == DB_DONE) { status = DB_OK; break; }
        if (status != DB_ROW) break;
        status = DB_OK;
        for (i = 0; status == DB_OK && i < batch->row_count; i++) {
            if (r->count == capacity) {
                capacity = capacity ? 2 * capacity : 16;
                grown = (db_value_t **)db_calloc(x->db, capacity, sizeof(*grown));
                if (!grown) { status = db_alloc_error(x->db); break; }
                if (r->count) memcpy(grown, r->row, r->count * sizeof(*grown));
                db_free(x->db, r->row);
                r->row = grown;
            }
            r->row[r->count] = (db_value_t *)db_calloc(x->db, r->width ? r->width : 1, sizeof(db_value_t));
            if (!r->row[r->count]) { status = db_alloc_error(x->db); break; }
            r->count++;
            for (j = 0; status == DB_OK && j < r->width; j++) {
                status = db_vector_cell(x->db, &batch->columns[j], i, &value);
                if (status == DB_OK) status = own(x->db, &value, &r->row[r->count - 1][j]);
            }
        }
    }
    db_reset(s);
    if (status != DB_OK) rows_clear(x->db, r);
    else r->open = 1;
    return status;
}

/* ---- running ------------------------------------------------------------ */

static db_status_t selector(run_t *x, db_psm_t *n, long *out)
{
    db_value_t value;
    db_status_t status;
    status = prepare_node(x, n);
    if (status == DB_OK) status = single_value(x, n->stmt, &value);
    if (status != DB_OK) return status;
    *out = value.type == DB_INTEGER ? value.u.basic.integer : 0;
    return DB_OK;
}

/* Whether a loop goes on after its body: LEAVE of it stops it, ITERATE of
 * it continues, anything else unwinds further. */
static int loop_control(run_t *x, const db_psm_t *n, int *stop)
{
    *stop = 0;
    if (!x->control) return 1;
    if (x->target == n && x->control == ITERATING) { x->control = 0; return 1; }
    if (x->target == n && x->control == LEAVING) x->control = 0;
    *stop = 1;
    return 0;
}

static int standard_code(int ch)
{
    return (ch >= '0' && ch <= '4') || (ch >= 'A' && ch <= 'H');
}

static db_status_t set_diagnostics(run_t *x, db_psm_t *n)
{
    const condition_t *c;
    db_value_t value;
    db_status_t status;
    size_t i;
    char text[24];
    if (n->flag && !x->handling)
        return fail_state(x, "0Z002", DB_STATE, "stacked diagnostics accessed without active handler");
    c = n->flag ? &x->stacked[x->handling - 1] : &x->current;
    if (n->number && (n->number != 1 || !c->active))
        return fail_state(x, "35000", DB_RANGE, "invalid condition number");
    for (i = 0; i < n->target_count; i++) {
        db_value_clear(&value);
        switch (n->items[i]) {
        case 0: value.type = DB_INTEGER; value.u.basic.integer = (long)x->row_count; break;
        case 1: value.type = DB_INTEGER; value.u.basic.integer = c->active ? 1 : 0; break;
        case 2: value.type = DB_TEXT; value.u.basic.text.data = c->sqlstate; value.u.basic.text.size = 5; break;
        case 3: value.type = DB_TEXT; value.u.basic.text.data = c->message;
            value.u.basic.text.size = strlen(c->message); break;
        case 4: value.type = DB_INTEGER; value.u.basic.integer = (long)strlen(c->message); break;
        case 5: case 6:
            /* Classes and subclasses beginning 0-4 or A-H are ISO 9075's. */
            strcpy(text, standard_code(c->sqlstate[0]) &&
                         (n->items[i] == 5 || standard_code(c->sqlstate[2])) ? "ISO 9075" : "DSA DB");
            value.type = DB_TEXT; value.u.basic.text.data = text; value.u.basic.text.size = strlen(text);
            break;
        default: value.type = DB_INTEGER; value.u.basic.integer = 1; break;
        }
        status = assign(x, n->targets[i], &value);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t signal(run_t *x, db_psm_t *n)
{
    db_value_t value;
    condition_t c;
    db_status_t status;
    char message[192];
    if (n->kind == PSM_RESIGNAL) {
        if (!x->handling) return fail_state(x, "0K000", DB_STATE, "resignal when handler not active");
        c = x->stacked[x->handling - 1];
    } else {
        memset(&c, 0, sizeof(c));
        c.code = DB_CONSTRAINT;
        strcpy(c.message, "unhandled user-defined exception");
    }
    if (n->sqlstate[0]) {
        strcpy(c.sqlstate, n->sqlstate);
        c.user[0] = '\0';
        if (n->target && !n->target->sqlstate[0]) strcpy(c.user, n->target->label);
        if (n->kind == PSM_RESIGNAL) c.code = DB_CONSTRAINT;
    }
    if (n->start != n->end) {
        status = prepare_node(x, n);
        if (status == DB_OK) status = single_value(x, n->stmt, &value);
        if (status != DB_OK) return status;
        if (value.type == DB_TEXT) {
            size_t size;
            size = value.u.basic.text.size < sizeof(c.message) - 1 ? value.u.basic.text.size : sizeof(c.message) - 1;
            memcpy(c.message, value.u.basic.text.data, size);
            c.message[size] = '\0';
        }
        db_value_release(x->db, &value);
    }
    strcpy(message, c.message);
    /* A condition declared without an SQLSTATE is matched by its name. */
    strcpy(x->user, c.user);
    return db_fail_state(x->db, c.sqlstate, c.code ? c.code : DB_CONSTRAINT, 0, message);
}

static db_status_t open_cursor(run_t *x, db_psm_t *cursor)
{
    rows_t *r;
    db_status_t status;
    size_t i;
    const char *name;
    r = &x->cursors[cursor->cursor_slot];
    if (r->open) return fail_state(x, "24000", DB_STATE, "invalid cursor state: the cursor is open");
    status = prepare_node(x, cursor);
    if (status == DB_OK) status = read_rows(x, cursor->stmt, r);
    if (status != DB_OK) return status;
    r->serial = ++x->opened;
    if (!cursor->with_return || x->r->function) return DB_OK;
    /* A result set describes its columns as the query does. */
    r->names = (char **)db_calloc(x->db, r->width ? r->width : 1, sizeof(char *));
    r->types = (db_type_t *)db_calloc(x->db, r->width ? r->width : 1, sizeof(db_type_t));
    if (!r->names || !r->types) status = db_alloc_error(x->db);
    for (i = 0; status == DB_OK && i < r->width; i++) {
        name = db_column_name(cursor->stmt, i);
        r->types[i] = db_column_type(cursor->stmt, i);
        r->names[i] = db_copy(x->db, name ? name : "", strlen(name ? name : ""));
        if (!r->names[i]) status = db_alloc_error(x->db);
    }
    if (status != DB_OK) rows_clear(x->db, r);
    return status;
}

static db_status_t fetch_cursor(run_t *x, db_psm_t *n)
{
    rows_t *r;
    db_status_t status;
    db_psm_var_t *room[DB_MAX_COLUMNS + 1], **targets;
    size_t i, count;
    r = &x->cursors[n->target->cursor_slot];
    if (!r->open) return fail_state(x, "24000", DB_STATE, "invalid cursor state: the cursor is not open");
    targets = n->targets;
    count = n->target_count;
    if (n->target->stmt) {
        status = into_targets(x, n, n->target->stmt, room, &targets, &count);
        if (status != DB_OK) return status;
    }
    if (count != r->width) return db_fail(x->db, DB_SYNTAX, 0, "FETCH needs one variable per column");
    if (r->next == r->count) {
        x->row_count = 0;
        return fail_state(x, "02000", DB_NOT_FOUND, "no data");
    }
    for (i = 0; i < r->width; i++) {
        status = assign(x, targets[i], &r->row[r->next][i]);
        if (status != DB_OK) return status;
    }
    r->next++;
    x->row_count = 1;
    return DB_OK;
}

static db_status_t run_for(run_t *x, db_psm_t *n)
{
    rows_t rows;
    db_status_t status;
    size_t i, j;
    int stop;
    memset(&rows, 0, sizeof(rows));
    status = prepare_node(x, n);
    if (status == DB_OK) status = read_rows(x, n->stmt, &rows);
    if (status != DB_OK) return raise(x, status);
    for (i = 0; status == DB_OK && i < rows.count; i++) {
        if (DB_INTERRUPTED(x->db)) { status = DB_CANCELLED; break; }
        for (j = 0; j < n->column_count; j++) {
            db_value_release(x->db, &x->frame.values[n->columns[j].slot]);
            status = own(x->db, &rows.row[i][j], &x->frame.values[n->columns[j].slot]);
            if (status != DB_OK) break;
        }
        if (status == DB_OK) status = run_list(x, n->body);
        if (status != DB_OK) break;
        if (!loop_control(x, n, &stop) && stop) break;
    }
    rows_clear(x->db, &rows);
    return status;
}

/* EXECUTE IMMEDIATE (T652): the value's text, prepared in the routine's
 * scope and run once. A query, or a statement that ends or starts a
 * transaction, is refused as the static forms are. */
static int name_char(char c);

/* A dynamic statement's PostgreSQL parameters $1, $2 ... (USING's
 * values) as ? markers; which value each marker takes, from 0, in
 * order[]. Strings, quoted names and comments stay as they are. */
static char *dollar_markers(db_t *db, const char *sql, size_t **order, size_t *count)
{
    size_t i, j, k, n, room;
    char *out;
    n = strlen(sql);
    *order = NULL;
    *count = room = 0;
    out = (char *)db_alloc(db, n + 1);
    if (!out) return NULL;
    for (i = j = 0; i < n;) {
        char c;
        c = sql[i];
        if (c == '\'' || c == '"') {
            int escapes;
            escapes = c == '\'' && i && (sql[i - 1] == 'e' || sql[i - 1] == 'E') && (i < 2 || !name_char(sql[i - 2]));
            out[j++] = sql[i++];
            while (i < n) {
                if (escapes && sql[i] == '\\' && i + 1 < n) { out[j++] = sql[i++]; out[j++] = sql[i++]; continue; }
                if (sql[i] == c) {
                    out[j++] = sql[i++];
                    if (i < n && sql[i] == c) { out[j++] = sql[i++]; continue; }
                    break;
                }
                out[j++] = sql[i++];
            }
            continue;
        }
        if (c == '-' && i + 1 < n && sql[i + 1] == '-') {
            while (i < n && sql[i] != '\n') out[j++] = sql[i++];
            continue;
        }
        if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
            out[j++] = sql[i++];
            out[j++] = sql[i++];
            while (i < n && !(sql[i] == '*' && i + 1 < n && sql[i + 1] == '/')) out[j++] = sql[i++];
            if (i < n) { out[j++] = sql[i++]; out[j++] = sql[i++]; }
            continue;
        }
        if (c == '$' && (!i || !name_char(sql[i - 1]))) {
            for (k = i + 1; k < n && name_char(sql[k]) && !(sql[k] >= '0' && sql[k] <= '9'); k++) {}
            if (k < n && sql[k] == '$') {
                /* $tag$ ... $tag$ */
                size_t length, at;
                length = k + 1 - i;
                for (at = k + 1; at + length <= n && memcmp(sql + at, sql + i, length); at++) {}
                if (at + length > n) at = n - length;
                memcpy(out + j, sql + i, at + length - i);
                j += at + length - i;
                i = at + length;
                continue;
            }
            if (k == i + 1 && k < n && sql[k] >= '0' && sql[k] <= '9') {
                size_t number;
                for (number = 0; k < n && sql[k] >= '0' && sql[k] <= '9'; k++)
                    if (number < 100000) number = number * 10 + (size_t)(sql[k] - '0');
                if (*count == room) {
                    size_t *grown;
                    room = room ? room * 2 : 8;
                    grown = (size_t *)db_alloc(db, room * sizeof(*grown));
                    if (!grown) { db_free(db, out); db_free(db, *order); *order = NULL; return NULL; }
                    if (*count) memcpy(grown, *order, *count * sizeof(*grown));
                    db_free(db, *order);
                    *order = grown;
                }
                (*order)[(*count)++] = number ? number - 1 : (size_t)-1;
                out[j++] = '?';
                i = k;
                continue;
            }
        }
        out[j++] = sql[i++];
    }
    out[j] = '\0';
    return out;
}

static db_status_t sink_rows(run_t *x, db_stmt_t *s, size_t *rows);

static db_status_t run_dynamic(run_t *x, db_psm_t *n)
{
    db_value_t value;
    db_stmt_t *s;
    db_status_t status;
    size_t *order, markers, count;
    db_psm_var_t *room[DB_MAX_COLUMNS + 1], **targets;
    char *sql;
    status = single_value(x, n->stmt, &value);
    if (status != DB_OK) return status;
    if (value.type != DB_TEXT) {
        db_value_release(x->db, &value);
        return db_fail(x->db, DB_TYPE, 0, value.type == DB_NULL ? "EXECUTE IMMEDIATE of a null statement" :
                                                              "EXECUTE IMMEDIATE takes a character string");
    }
    sql = (char *)db_alloc(x->db, value.u.basic.text.size + 1);
    if (!sql) {
        db_value_release(x->db, &value);
        return db_alloc_error(x->db);
    }
    memcpy(sql, value.u.basic.text.data, value.u.basic.text.size);
    sql[value.u.basic.text.size] = '\0';
    db_value_release(x->db, &value);
    order = NULL;
    markers = count = 0;
    if (n->using) {
        /* USING's values are $1, $2 ... as PostgreSQL numbers them. */
        char *marked;
        marked = dollar_markers(x->db, sql, &order, &markers);
        db_free(x->db, sql);
        if (!marked) return db_alloc_error(x->db);
        sql = marked;
    }
    status = prepare_text(x, n->scope, sql, &s);
    if (status != DB_OK) { db_free(x->db, order); return status; }
    if (s->kind == ST_BEGIN || s->kind == ST_COMMIT || s->kind == ST_ROLLBACK || s->kind == ST_SAVEPOINT ||
        s->kind == ST_ROLLBACK_TO || s->kind == ST_RELEASE || s->kind == ST_SET_TRANSACTION ||
        s->kind == ST_CHECKPOINT || s->kind == ST_VACUUM)
        status = db_fail(x->db, DB_STATE, 0, "a routine cannot end or start transactions");
    else if (n->target_count && !db_column_count(s))
        status = db_fail_state(x->db, "42601", DB_SYNTAX, 0, "INTO used with a command that cannot return data");
    else if (n->target_count && (status = into_targets(x, n, s, room, &targets, &count)) != DB_OK) {}
    else if (n->target_count && db_column_count(s) != count)
        status = db_fail(x->db, DB_SYNTAX, 0, "INTO needs one variable per column");
    else if (n->flag == 1 && (s->kind != ST_SELECT || db_column_count(s) != x->r->table_count))
        status = db_fail(x->db, DB_SYNTAX, 0,
                         "RETURN QUERY needs a query of one column per column of the function's table");
    else if (n->flag == 1 && !x->sink)
        status = db_fail(x->db, DB_STATE, 0, "a table function's rows are read in FROM");
    /* PL/pgSQL drops a query's rows; SQL/PSM's dynamic statement is none. */
    else if (!n->target_count && n->flag != 1 && db_column_count(s) && !x->r->plpgsql)
        status = db_fail(x->db, DB_SYNTAX, 0, "a query in a routine needs INTO or a cursor");
    if (status == DB_OK) status = access_check(x, s, 1);
    if (status == DB_OK && n->using) {
        /* Each marker takes its USING value; ? markers theirs in order. */
        const db_batch_t *batch;
        size_t i, k, width;
        width = db_column_count(n->using);
        status = first_row(n->using, &batch);
        for (i = 0; status == DB_ROW && i < db_parameter_count(s); i++) {
            k = i < markers ? order[i] : i;
            if (k >= width) {
                char why[80];
                sprintf(why, "there is no parameter $%lu", (unsigned long)k + 1);
                status = db_fail_state(x->db, "42P02", DB_NOT_FOUND, 0, why);
                break;
            }
            status = db_vector_cell(x->db, &batch->columns[k], 0, &value);
            if (status == DB_OK) status = db_bind_cell(s, i + 1, &value);
            if (status == DB_OK) status = DB_ROW;
        }
        if (status == DB_ROW || status == DB_DONE) status = DB_OK;
        db_reset(n->using);
    }
    db_free(x->db, order);
    if (status == DB_OK && n->flag == 1) {
        /* RETURN QUERY EXECUTE: the query's rows are the function's. */
        size_t rows;
        status = sink_rows(x, s, &rows);
        x->row_count = status == DB_OK ? rows : 0;
    } else if (status == DB_OK && n->target_count) {
        status = row_into(x, s, targets, count, n->into_mode);
        if (status == DB_OK && s->kind != ST_SELECT) x->row_count = x->into_changes;
        x->changed += s->kind != ST_SELECT && status == DB_OK ? x->into_changes : 0;
    } else if (status == DB_OK && db_column_count(s)) {
        /* PostgreSQL's EXECUTE of a query without INTO: its rows go. */
        const db_batch_t *batch;
        size_t rows;
        status = db_execute(s);
        rows = 0;
        if (status == DB_OK) {
            while ((status = db_next(s, &batch)) == DB_ROW) rows += batch->row_count;
            if (status == DB_DONE) status = DB_OK;
        }
        x->row_count = status != DB_OK ? 0 : s->kind == ST_SELECT ? rows : db_changes(s);
        if (s->kind != ST_SELECT) x->changed += x->row_count;
    } else if (status == DB_OK) {
        status = db_execute(s);
        x->row_count = status == DB_OK ? db_changes(s) : 0;
        x->changed += x->row_count;
    }
    db_finalize(s);
    return status;
}

static db_status_t run_call(run_t *x, db_psm_t *n)
{
    const db_batch_t *batch;
    db_value_t value;
    db_stmt_t *s;
    db_status_t status;
    size_t i;
    s = n->stmt;
    status = db_raw_bits(s, DB_RAW_REALS | DB_RAW_VALUES);
    if (status == DB_OK) status = db_execute(s);
    /* The OUT arguments' row; result sets returned to a routine close. */
    if (status != DB_OK || !s->returning) { db_reset(s); return status; }
    do status = db_next(s, &batch);
    while (status == DB_ROW && !batch->row_count);
    for (i = 0; status == DB_ROW && i < db_column_count(s); i++) {
        status = db_vector_cell(x->db, &batch->columns[i], 0, &value);
        if (status == DB_OK) status = assign(x, n->targets[s->call_outs[i]], &value);
        if (status == DB_OK) status = DB_ROW;
    }
    db_reset(s);
    return status == DB_ROW || status == DB_DONE ? DB_OK : status;
}

/* A statement that can raise a condition; handlers see what it raised. */
/* RETURN NEXT and RETURN QUERY: rows of a table function's result, for
 * the derived table that reads it. RETURN NEXT without values returns the
 * table's columns as their variables hold them; ROW_COUNT counts a
 * query's rows. */
/* A query's rows, each to the table function's sink. */
static db_status_t sink_rows(run_t *x, db_stmt_t *s, size_t *rows)
{
    const db_batch_t *batch;
    db_value_t row[DB_MAX_COLUMNS];
    db_status_t status;
    size_t i, r;
    *rows = 0;
    status = db_raw_bits(s, DB_RAW_REALS | DB_RAW_VALUES);
    if (status == DB_OK) status = db_execute(s);
    while (status == DB_OK) {
        status = db_next(s, &batch);
        if (status != DB_ROW) break;
        status = DB_OK;
        for (r = 0; status == DB_OK && r < batch->row_count; r++) {
            for (i = 0; status == DB_OK && i < x->r->table_count; i++)
                status = db_vector_cell(x->db, &batch->columns[i], r, &row[i]);
            if (status == DB_OK) status = x->sink(x->sink_user, row);
            ++*rows;
        }
    }
    return status == DB_DONE ? DB_OK : status;
}

static db_status_t return_rows(run_t *x, db_psm_t *n)
{
    db_value_t row[DB_MAX_COLUMNS];
    db_status_t status;
    size_t i, rows;
    if (!x->sink) return db_fail(x->db, DB_STATE, 0, "a table function's rows are read in FROM");
    if (n->target) {
        for (i = 0; i < x->r->table_count; i++) row[i] = x->frame.values[n->target->columns[i].slot];
        return x->sink(x->sink_user, row);
    }
    if (!n->stmt) return x->sink(x->sink_user, x->frame.values + x->r->table_slot);
    status = sink_rows(x, n->stmt, &rows);
    db_reset(n->stmt);
    if (n->kind == PSM_RETURN_QUERY) x->row_count = rows;
    return status;
}

/* SET (targets) = (row) and SELECT ... INTO: the row into the targets. */
static db_status_t row_assign(run_t *x, db_psm_t *n, int empty_is_null)
{
    db_psm_var_t *room[DB_MAX_COLUMNS + 1], **targets;
    size_t count;
    db_status_t status;
    status = into_targets(x, n, n->stmt, room, &targets, &count);
    if (status != DB_OK) return status;
    return row_into(x, n->stmt, targets, count, empty_is_null);
}

static db_status_t leaf(run_t *x, db_psm_t *n)
{
    db_value_t value;
    db_status_t status;
    size_t i;
    status = prepare_node(x, n);
    if (status != DB_OK) return status;
    switch (n->kind) {
    case PSM_SQL:
        status = db_execute(n->stmt);
        x->row_count = status == DB_OK ? db_changes(n->stmt) : 0;
        x->changed += x->row_count;
        db_reset(n->stmt);
        return status;
    case PSM_EXECUTE:
        return run_dynamic(x, n);
    case PSM_SET:
        if (!n->flag) {
            status = single_value(x, n->stmt, &value);
            if (status == DB_OK) status = assign(x, n->targets[0], &value);
            db_value_release(x->db, &value);
            return status;
        }
        return row_assign(x, n, 1);
    case PSM_SELECT_INTO:
        if (n->stmt->kind == ST_SELECT) return row_assign(x, n, 0);
        /* A change's RETURNING row: NULLs for none; its rows count. */
        status = row_assign(x, n, 2);
        x->row_count = status == DB_OK ? x->into_changes : 0;
        x->changed += x->row_count;
        return status;
    case PSM_VARIABLE:
        db_value_clear(&value);
        if (n->stmt) status = single_value(x, n->stmt, &value);
        for (i = 0; status == DB_OK && i < n->target_count; i++) {
            x->frame.types[n->targets[i]->slot] = n->targets[i]->type;
            status = assign(x, n->targets[i], &value);
        }
        db_value_release(x->db, &value);
        return status;
    case PSM_SIGNAL: case PSM_RESIGNAL:
        return signal(x, n);
    case PSM_CALL:
        return run_call(x, n);
    case PSM_OPEN:
        return open_cursor(x, n->target);
    case PSM_FETCH:
        return fetch_cursor(x, n);
    case PSM_CLOSE:
        if (!x->cursors[n->target->cursor_slot].open)
            return fail_state(x, "24000", DB_STATE, "invalid cursor state: the cursor is not open");
        rows_clear(x->db, &x->cursors[n->target->cursor_slot]);
        return DB_OK;
    case PSM_DIAGNOSTICS:
        return set_diagnostics(x, n);
    case PSM_RETURN:
        db_value_release(x->db, &x->result);
        if (n->stmt) status = single_value(x, n->stmt, &x->result);
        if (status != DB_OK) return status;
        x->returned = 1;
        x->control = RETURNING;
        x->target = NULL;
        return DB_OK;
    case PSM_RETURN_NEXT: case PSM_RETURN_QUERY:
        return return_rows(x, n);
    default:
        return DB_OK;
    }
}

static db_status_t run_block(run_t *x, db_psm_t *n)
{
    db_psm_t *d;
    db_status_t status;
    if (x->block_count == sizeof(x->blocks) / sizeof(*x->blocks))
        return db_fail(x->db, DB_LIMIT, 0, "blocks nest too deeply");
    n->mark = ds_vec_size(&x->db->journal);
    x->blocks[x->block_count++] = n;
    status = run_list(x, n->body);
    x->block_count--;
    /* Its cursors close as it ends, but a WITH RETURN cursor still open
     * then becomes a result set of the procedure. */
    for (d = n->body; d; d = d->next) {
        if (d->kind != PSM_CURSOR) continue;
        if (status == DB_OK && d->with_return && x->cursors[d->cursor_slot].open && !x->r->function)
            status = keep_result(x->db, &x->cursors[d->cursor_slot], &x->results);
        rows_clear(x->db, &x->cursors[d->cursor_slot]);
    }
    if (x->control && x->target == n && (x->control == LEAVING || x->control == EXITING)) x->control = 0;
    return status;
}

static db_status_t run_statement(run_t *x, db_psm_t *n)
{
    db_status_t status;
    long more;
    int stop;
    if (DB_INTERRUPTED(x->db)) return DB_CANCELLED;
    switch (n->kind) {
    case PSM_BLOCK:
        return run_block(x, n);
    case PSM_LOOP:
        for (;;) {
            status = run_list(x, n->body);
            if (status != DB_OK) return status;
            if (!loop_control(x, n, &stop) && stop) return DB_OK;
            if (DB_INTERRUPTED(x->db)) return DB_CANCELLED;
        }
    case PSM_WHILE:
        for (;;) {
            more = 0;
            status = selector(x, n, &more);
            if (status != DB_OK) status = raise(x, status);
            if (status != DB_OK || x->control || !more) return status;
            status = run_list(x, n->body);
            if (status != DB_OK) return status;
            if (!loop_control(x, n, &stop) && stop) return DB_OK;
            if (DB_INTERRUPTED(x->db)) return DB_CANCELLED;
        }
    case PSM_REPEAT:
        for (;;) {
            status = run_list(x, n->body);
            if (status != DB_OK) return status;
            if (!loop_control(x, n, &stop) && stop) return DB_OK;
            more = 1;
            status = selector(x, n, &more);
            if (status != DB_OK) status = raise(x, status);
            if (status != DB_OK || x->control || more) return status;
            if (DB_INTERRUPTED(x->db)) return DB_CANCELLED;
        }
    case PSM_FOR:
        return run_for(x, n);
    case PSM_IF: case PSM_CASE:
        status = selector(x, n, &more);
        if (status != DB_OK) return raise(x, status);
        if (more > 0) return run_list(x, n->branches[more - 1]);
        if (n->has_else) return run_list(x, n->branches[n->branch_count]);
        if (n->kind == PSM_CASE)
            return raise(x, fail_state(x, "20000", DB_NOT_FOUND, "case not found for CASE statement"));
        return DB_OK;
    case PSM_LEAVE:
        x->control = LEAVING;
        x->target = n->target;
        return DB_OK;
    case PSM_ITERATE:
        x->control = ITERATING;
        x->target = n->target;
        return DB_OK;
    case PSM_HANDLER: case PSM_CONDITION: case PSM_CURSOR:
        return DB_OK;
    default:
        status = leaf(x, n);
        if (status == DB_OK && n->kind != PSM_DIAGNOSTICS) x->current.active = 0;
        return status == DB_OK ? DB_OK : raise(x, status);
    }
}

static db_status_t run_list(run_t *x, db_psm_t *n)
{
    db_status_t status;
    for (; n; n = n->next) {
        status = run_statement(x, n);
        if (status != DB_OK || x->control) return status;
    }
    return DB_OK;
}

/* ---- checking at CREATE ------------------------------------------------- */

/* Compile every statement in the order it would run, FOR loops before
 * their bodies, so CREATE PROCEDURE reports what would fail. */
/* A routine the statement calls that does not exist yet: routines may
 * depend on each other cyclically (T655), so the call resolves when the
 * statement runs. */
static int later_routine(const db_t *db)
{
    return !strcmp(db->error.sqlstate, "42883") ||
           (db->error.code == DB_NOT_FOUND && strstr(db->error.message, "unknown procedure") != NULL);
}

/* A statement that reads a record before the text assigns it: whether it
 * is assigned when the statement runs is the run's to say. */
static int unassigned_record(const db_t *db)
{
    return !strcmp(db->error.sqlstate, "55000") && strstr(db->error.message, "is not assigned yet") != NULL;
}

static db_status_t check_fetch(run_t *x, db_psm_t *n)
{
    db_psm_var_t *room[DB_MAX_COLUMNS + 1], **targets;
    size_t count;
    db_status_t status;
    status = into_targets(x, n, n->target->stmt, room, &targets, &count);
    if (status == DB_OK && db_column_count(n->target->stmt) != count)
        status = db_fail(x->db, DB_SYNTAX, 0, "FETCH needs one variable per column");
    return status;
}

static db_status_t check_list(run_t *x, db_psm_t *n)
{
    db_status_t status;
    size_t i;
    for (; n; n = n->next) {
        /* A body that changes the schema compiles its statements as they
         * run: what they name may not exist yet. */
        status = x->r->changes_schema ? DB_OK : prepare_node(x, n);
        if (status != DB_OK && (later_routine(x->db) || unassigned_record(x->db))) {
            db_clear_error(x->db);
            status = DB_OK;
        }
        if (status != DB_OK) return status;
        if (n->kind == PSM_FETCH && n->target->stmt) status = check_fetch(x, n);
        if (status != DB_OK) return status;
        if (n->kind == PSM_HANDLER) status = check_list(x, n->body);
        else status = check_list(x, n->body);
        for (i = 0; status == DB_OK && n->branches && i <= n->branch_count; i++)
            status = check_list(x, n->branches[i]);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* ---- entry points ------------------------------------------------------- */

static void run_free(run_t *x)
{
    db_psm_t *n;
    size_t i;
    for (n = x->r->nodes; n; n = n->chain) {
        db_finalize(n->stmt);
        n->stmt = NULL;
        db_finalize(n->using);
        n->using = NULL;
    }
    for (i = 0; x->cursors && i < x->r->cursors; i++) rows_clear(x->db, &x->cursors[i]);
    db_free(x->db, x->cursors);
    for (i = 0; i < x->frame.count; i++) db_value_release(x->db, &x->frame.values[i]);
    db_free(x->db, x->frame.values);
    db_free(x->db, x->frame.types);
    db_result_sets_free(x->db, x->results);
    x->results = NULL;
    db_finalize(x->scratch);
    x->scratch = NULL;
}

/* The procedure's result sets go to its CALL statement in the order their
 * cursors opened, as many as DYNAMIC RESULT SETS allows; the rest close. */
static void hand_results(run_t *x, db_stmt_t *s)
{
    db_result_set_t *sorted, *rs, **at;
    size_t kept;
    sorted = NULL;
    while (x->results) {
        rs = x->results;
        x->results = rs->next;
        for (at = &sorted; *at && (*at)->serial < rs->serial; at = &(*at)->next) {}
        rs->next = *at;
        *at = rs;
    }
    for (kept = 0, at = &sorted; *at && kept < x->r->result_sets; at = &(*at)->next) kept++;
    db_result_sets_free(x->db, *at);
    *at = NULL;
    db_result_sets_free(x->db, s->result_sets);
    s->result_sets = sorted;
    s->result_count = kept;
    s->result_index = s->result_row = 0;
}

void db_routine_free(db_t *db, db_routine_t *r)
{
    db_finalize(r->owner);
    r->owner = NULL;
    (void)db;
}

static db_status_t run_new(db_t *db, const char *key, const char *text, db_routine_t *r, run_t *x)
{
    db_status_t status;
    size_t i;
    memset(x, 0, sizeof(*x));
    x->db = db;
    x->key = key;
    status = db_routine_parse(db, text, 1, r);
    if (status != DB_OK) return status;
    db_routine_label(r, key ? db_bare_name(key) : "block");
    x->r = r;
    status = frame_grow(x, r->slots);
    if (status == DB_OK && r->cursors) {
        x->cursors = (rows_t *)db_calloc(db, r->cursors, sizeof(*x->cursors));
        if (!x->cursors) status = db_alloc_error(db);
    }
    for (i = 0; status == DB_OK && i < r->count; i++) x->frame.types[i] = r->types[i];
    return status;
}

db_status_t db_procedure_check(db_t *db, const char *key, const char *text)
{
    db_routine_t r;
    run_t x;
    db_frame_t *frame;
    db_status_t status;
    frame = db->frame;
    status = run_new(db, key, text, &r, &x);
    x.checking = 1;
    db->frame = &x.frame;
    if (status == DB_OK) status = check_list(&x, r.body);
    db->frame = frame;
    if (x.r) run_free(&x);
    db_routine_free(db, &r);
    if (status != DB_OK)
        db_prefix_error(db, strncmp(text, "FUNCTION ", 9) ? "procedure" : "function", db_bare_name(key), 0);
    return status;
}

/* Whether n arguments can call the procedure: its last parameters, or
 * those named arguments leave out, may take their defaults (T522, T523). */
static int call_arity(const db_routine_t *r, size_t n)
{
    size_t j, defaults;
    if (n > r->count) return 0;
    for (j = defaults = 0; j < r->count; j++) defaults += r->defaults[j] != NULL;
    return r->count - n <= defaults;
}

/* CALL's arguments and OUT columns, when it is prepared: OUT and INOUT
 * parameters come back as one row, read from the callee's frame. */
db_status_t db_call_prepare(db_stmt_t *s)
{
    db_routine_t r;
    db_table_t **found;
    const char *key;
    db_projection_t projection;
    db_expr_t *expr;
    db_program_t *program;
    db_status_t status;
    size_t i, outs;
    key = s->call_name;
    found = NULL;
    if (s->call_text) status = db_routine_parse(s->db, s->call_text, 0, &r);
    else {
        found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
        if ((!found || !db_is_procedure(*found)) && !s->db->overloads)
            return db_fail(s->db, DB_NOT_FOUND, 0, "unknown procedure");
        status = found && db_is_procedure(*found) ? db_routine_parse(s->db, (*found)->view_text, 0, &r) :
                 DB_NOT_FOUND;
    }
    if (status != DB_OK && status != DB_NOT_FOUND) return status;
    if (status == DB_NOT_FOUND || !call_arity(&r, s->call_count)) {
        /* Overloads (T341): procedures of the name differ in how many
         * parameters they take. */
        char overload[64];
        unsigned n;
        if (status == DB_OK) db_routine_free(s->db, &r);
        status = DB_NOT_FOUND;
        for (n = 2; s->db->overloads && n <= DB_MAX_OVERLOADS && status == DB_NOT_FOUND; n++) {
            if (!db_overload_key(s->call_name, n, overload)) break;
            key = overload;
            found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
            if (!found || !db_is_procedure(*found)) continue;
            status = db_routine_parse(s->db, (*found)->view_text, 0, &r);
            if (status != DB_OK) return status;
            if (call_arity(&r, s->call_count)) {
                s->call_name = db_arena_copy(s, overload, strlen(overload));
                if (!s->call_name) { db_routine_free(s->db, &r); return db_alloc_error(s->db); }
            } else {
                db_routine_free(s->db, &r);
                status = DB_NOT_FOUND;
            }
        }
        if (status != DB_OK) {
            key = s->call_name;
            found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
            return found && db_is_procedure(*found) ?
                db_fail(s->db, DB_TYPE, 0, "wrong number of arguments for the procedure") :
                db_fail(s->db, DB_NOT_FOUND, 0, "unknown procedure");
        }
    }
    /* Named arguments (T521) take their parameters' positions; the parser
     * checked that they follow the positional ones and differ. Parameters
     * left out take their defaults, read in the procedure's schema. */
    if (s->call_arg_names || s->call_count < r.count) {
        db_expr_t *ordered[DB_MAX_COLUMNS], **args;
        size_t j, k;
        for (j = 0; j < r.count; j++) ordered[j] = NULL;
        for (k = 0; k < s->call_count; k++) {
            if (!s->call_arg_names || !s->call_arg_names[k]) { ordered[k] = s->call_args[k]; continue; }
            for (j = 0; j < r.count && strcmp(r.names[j], s->call_arg_names[k]); j++) {}
            if (j == r.count || ordered[j]) {
                db_routine_free(s->db, &r);
                return db_fail(s->db, j == r.count ? DB_NOT_FOUND : DB_SYNTAX, 0,
                               j == r.count ? "the procedure has no parameter of that name" :
                                              "a parameter is given twice");
            }
            ordered[j] = s->call_args[k];
        }
        for (j = 0; j < r.count; j++) {
            if (ordered[j]) continue;
            if (!r.defaults[j]) {
                db_routine_free(s->db, &r);
                return db_fail(s->db, DB_TYPE, 0, "wrong number of arguments for the procedure");
            }
            status = db_parse_expression(s, s->call_name, r.defaults[j], &ordered[j]);
            if (status != DB_OK) { db_routine_free(s->db, &r); return status; }
        }
        args = s->call_args;
        if (r.count > s->call_count) args = (db_expr_t **)db_arena_alloc(s, r.count * sizeof(*args));
        if (!args) { db_routine_free(s->db, &r); return db_alloc_error(s->db); }
        memcpy(args, ordered, r.count * sizeof(*ordered));
        s->call_args = args;
        s->call_count = r.count;
        s->call_arg_names = NULL;
    }
    if (!s->stack) s->stack = (db_value_t *)db_calloc(s->db, s->nodes + 2, sizeof(db_value_t));
    if (!s->stack) { db_routine_free(s->db, &r); return db_alloc_error(s->db); }
    s->call_programs = (db_program_t **)db_arena_alloc(s, (r.count + 1) * sizeof(*s->call_programs));
    s->call_outs = (size_t *)db_arena_alloc(s, (r.count + 1) * sizeof(size_t));
    if (!s->call_programs || !s->call_outs) status = db_alloc_error(s->db);
    for (i = 0; status == DB_OK && i < r.count; i++)
        status = db_program_new(s, s->call_args[i], &s->call_programs[i], 0, 0);
    for (i = 0, outs = 0; status == DB_OK && i < r.count; i++) {
        if (r.modes[i] == 1) continue;
        expr = (db_expr_t *)db_arena_alloc(s, sizeof(*expr));
        if (!expr) { status = db_alloc_error(s->db); break; }
        memset(expr, 0, sizeof(*expr));
        expr->op = OP_VARIABLE;
        expr->index = i;
        expr->value.u.variable.type = (int)r.types[i].type;
        expr->value.u.variable.scale = r.types[i].scale;
        expr->value.u.variable.smallint = (unsigned char)r.types[i].smallint;
        expr->value.u.variable.pg_type = r.types[i].pg_type;
        status = db_program_new(s, expr, &program, 0, 0);
        if (status != DB_OK) break;
        memset(&projection, 0, sizeof(projection));
        projection.name = db_arena_copy(s, r.names[i], strlen(r.names[i]));
        projection.named = 1;
        projection.program = program;
        if (!projection.name || ds_vec_push(&s->projections, &projection) != DS_OK) {
            status = db_alloc_error(s->db); break;
        }
        s->call_outs[outs++] = i;
    }
    if (status == DB_OK && outs) s->returning = 1;
    if (status == DB_OK) {
        static const char *const order[] = {"NO SQL", "CONTAINS SQL", "READS SQL DATA", "MODIFIES SQL DATA"};
        int k;
        for (k = 0; k < 4 && (!r.access || strcmp(order[k], r.access)); k++) {}
        s->call_access = r.access && k < 4 ? k + 1 : 0;
    }
    db_routine_free(s->db, &r);
    return status;
}

static db_psm_var_t *param_var(db_routine_t *r, size_t i)
{
    db_psm_var_t *v;
    for (v = r->params; v; v = (db_psm_var_t *)v->outer)
        if (v->slot == i) return v;
    return NULL;
}

static int name_char(char c)
{
    return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 128;
}

size_t db_block_markers(const char *text, size_t *offsets, size_t *lengths, size_t room)
{
    size_t i, j, n;
    n = 0;
    for (i = 0; text[i]; i++) {
        char c;
        c = text[i];
        if (c == '\'' || c == '"') {
            /* E'...' takes backslash escapes. */
            int escapes;
            escapes = c == '\'' && i && (text[i - 1] == 'e' || text[i - 1] == 'E') &&
                      (i < 2 || !name_char(text[i - 2]));
            for (i++; text[i]; i++)
                if (escapes && text[i] == '\\' && text[i + 1]) i++;
                else if (text[i] == c) {
                    if (text[i + 1] != c) break;
                    i++;
                }
            if (!text[i]) break;
        } else if (c == '$' && (!i || !name_char(text[i - 1])) && text[i + 1] && !isdigit((unsigned char)text[i + 1]) &&
                   (text[i + 1] == '$' || name_char(text[i + 1]))) {
            /* $tag$...$tag$ is a string; $name a marker. */
            for (j = i + 1; text[j] != '$' && name_char(text[j]); j++) {}
            if (text[j] == '$') {
                size_t length;
                const char *close;
                length = j + 1 - i;
                for (close = strchr(text + j + 1, '$'); close && strncmp(close, text + i, length);
                     close = strchr(close + 1, '$')) {}
                if (!close) break;
                i = (size_t)(close - text) + length - 1;
                continue;
            }
            if (offsets && n < room) {
                offsets[n] = i;
                lengths[n] = j - i;
            }
            n++;
            i = j - 1;
        } else if (c == '-' && text[i + 1] == '-') {
            while (text[i + 1] && text[i + 1] != '\n') i++;
        } else if (c == '/' && text[i + 1] == '*') {
            for (i += 2; text[i] && !(text[i] == '*' && text[i + 1] == '/'); i++) {}
            if (!text[i]) break;
            i++;
        } else if (c == '?') {
            if (offsets && n < room) {
                offsets[n] = i;
                lengths[n] = 1;
            }
            n++;
        }
    }
    return n;
}

/* The block parameter of each marker: a ? its own, a $name the one of
 * its name (made by the first). How many there are, or DB_NONE when
 * names is set and they are not names' (the block's parameters). */
size_t db_block_slots(const char *text, const size_t *at, const size_t *len, size_t n, size_t *slots,
                      const ds_vec_t *names)
{
    size_t i, j, count;
    count = 0;
    for (i = 0; i < n; i++) {
        for (j = 0; len[i] > 1 && j < i; j++)
            if (len[j] == len[i] && !memcmp(text + at[j], text + at[i], len[i])) break;
        if (len[i] > 1 && j < i) {
            slots[i] = slots[j];
            continue;
        }
        slots[i] = count++;
        if (names) {
            const db_parameter_t *p;
            if (slots[i] >= ds_vec_size(names)) return DB_NONE;
            p = (const db_parameter_t *)ds_vec_at((ds_vec_t *)names, slots[i]);
            if ((len[i] > 1) != (p->name != NULL) ||
                (p->name && (strlen(p->name) != len[i] - 1 || memcmp(p->name, text + at[i] + 1, len[i] - 1))))
                return DB_NONE;
        }
    }
    return names && count != ds_vec_size(names) ? DB_NONE : count;
}

/* A block's text with each ? and $name its parameter's value, as a
 * literal. */
static db_status_t bind_block(db_stmt_t *s, const char *text, char **out)
{
    db_sql_text_t b;
    size_t *at, n, i, from;
    db_status_t status;
    *out = NULL;
    n = db_block_markers(text, NULL, NULL, 0);
    at = (size_t *)db_alloc(s->db, 3 * n * sizeof(size_t) + 1);
    if (!at) return db_alloc_error(s->db);
    db_block_markers(text, at, at + n, n);
    if (db_block_slots(text, at, at + n, n, at + 2 * n, &s->parameters) == DB_NONE) {
        db_free(s->db, at);
        return db_fail(s->db, DB_STATE, 0, "the block's parameters changed; prepare again");
    }
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    status = DB_OK;
    for (i = 0, from = 0; i < n && status == DB_OK; i++) {
        const db_parameter_t *p;
        db_column_t c;
        p = (const db_parameter_t *)ds_vec_at(&s->parameters, at[2 * n + i]);
        if (!p->bound) {
            status = db_fail_state(s->db, "07002", DB_STATE, 0, "a parameter of the block is not bound");
            break;
        }
        db_sql_add(&b, text + from, at[i] - from);
        from = at[i] + at[n + i];
        memset(&c, 0, sizeof(c));
        c.type = p->value.type;
        c.char_limit = -1;
        if (c.type == DB_INTERVAL_YM) c.precision = DB_QUALIFIER(DB_FIELD_YEAR, DB_FIELD_MONTH);
        if (c.type == DB_INTERVAL_DT) {
            c.precision = DB_QUALIFIER(DB_FIELD_DAY, DB_FIELD_SECOND);
            c.scale = 6;
        }
        if (c.type == DB_DOUBLE) {
            /* As itself, not as the decimal its digits spell. */
            db_sql_put(&b, "CAST(");
            status = db_sql_literal(s->db, &b, &c, &p->value);
            db_sql_put(&b, " AS DOUBLE PRECISION)");
        } else status = db_sql_literal(s->db, &b, &c, &p->value);
    }
    if (status == DB_OK) db_sql_put(&b, text + from);
    db_free(s->db, at);
    if (status == DB_OK && b.failed) status = db_alloc_error(s->db);
    if (status != DB_OK) {
        db_free(s->db, b.data);
        return status;
    }
    *out = b.data;
    return DB_OK;
}

/* Run CALL: arguments to the parameters, the body, OUT values back. */
db_status_t db_call(db_stmt_t *s)
{
    db_t *db;
    db_table_t **found;
    const char *key;
    db_routine_t *r;
    run_t *x;
    db_frame_t *frame;
    db_value_t value;
    db_status_t status;
    size_t i;
    char *bound;
    db = s->db;
    key = s->call_name;
    found = NULL;
    bound = NULL;
    if (!s->call_text) {
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        if (!found || !db_is_procedure(*found)) return db_fail(db, DB_NOT_FOUND, 0, "unknown procedure");
    }
    if (db->call_depth >= 32) return db_fail(db, DB_LIMIT, 0, "procedure calls nest too deeply");
    /* On the heap: calls nest, and the C stack is the caller's. */
    r = (db_routine_t *)db_calloc(db, 1, sizeof(*r));
    x = (run_t *)db_calloc(db, 1, sizeof(*x));
    if (!r || !x) {
        db_free(db, r);
        db_free(db, x);
        return db_alloc_error(db);
    }
    if (found) status = run_new(db, (*found)->name, (*found)->view_text, r, x);
    else if (ds_vec_size(&s->parameters)) {
        /* A block's parameters, written in as literals; the routine
         * reads its text until it ends. */
        status = bind_block(s, s->call_text, &bound);
        if (status == DB_OK) status = run_new(db, NULL, bound, r, x);
    } else status = run_new(db, NULL, s->call_text, r, x);
    for (i = 0; status == DB_OK && i < r->count; i++) {
        status = db_eval(s, s->call_programs[i], NULL, &value);
        if (status == DB_OK && r->modes[i] != 2) status = assign(x, param_var(r, i), &value);
    }
    frame = db->frame;
    x->frame.refuses = frame_refuses(x, frame);
    db->frame = &x->frame;
    db->call_depth++;
    if (status == DB_OK) status = run_statement(x, r->body);
    if (status == DB_OK && x->control == EXITING) x->control = 0;
    db->call_depth--;
    if (status != DB_OK && status != DB_NOMEM && found) db_prefix_error(db, "procedure", db_bare_name(key), 0);
    if (status == DB_OK && s->returning) status = db_return_row(s, NULL);
    if (status == DB_OK && x->results) hand_results(x, s);
    /* BEGIN ATOMIC ... END: the rows its statements changed. */
    if (status == DB_OK && !found) s->changes = x->changed;
    db->frame = frame;
    if (x->r) run_free(x);
    db_routine_free(db, r);
    db_free(db, r);
    db_free(db, x);
    db_free(db, bound);
    return status;
}

/* ---- SQL/PSM functions -------------------------------------------------- */

/* A call site keeps its function's compiled routine until its statement
 * resets: one parse and compile per execution, not one per row. */
void db_function_cache_free(db_t *db, db_call_t *call)
{
    run_t *x;
    x = (run_t *)call->cache;
    if (!x) return;
    call->cache = NULL;
    if (x->r) run_free(x);
    db_routine_free(db, &x->routine);
    db_value_release(db, &x->result);
    db_free(db, x);
}

static void run_reset(run_t *x)
{
    size_t i;
    for (i = 0; i < x->frame.count; i++) db_value_release(x->db, &x->frame.values[i]);
    for (i = 0; x->cursors && i < x->r->cursors; i++) rows_clear(x->db, &x->cursors[i]);
    db_value_release(x->db, &x->result);
    x->control = 0;
    x->target = NULL;
    x->returned = 0;
    x->handling = 0;
    x->block_count = 0;
    x->row_count = 0;
    x->user[0] = '\0';
    memset(&x->current, 0, sizeof(x->current));
}

db_status_t db_function_run(db_stmt_t *s, db_call_t *call, db_value_t *args, db_value_t *out)
{
    db_t *db;
    db_table_t **found;
    const char *key;
    run_t *x;
    db_frame_t *frame;
    db_status_t status;
    size_t i;
    db = s->db;
    db_value_clear(out);
    if (db->call_depth >= 32) return db_fail(db, DB_LIMIT, 0, "routine calls nest too deeply");
    x = (run_t *)call->cache;
    if (x && !x->busy) run_reset(x);
    else {
        key = call->name;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        if (!found || !db_is_function(*found) || db_is_procedure(*found))
            return db_fail(db, DB_NOT_FOUND, 0, "unknown function");
        x = (run_t *)db_calloc(db, 1, sizeof(*x));
        if (!x) return db_alloc_error(db);
        status = run_new(db, (*found)->name, (*found)->view_text, &x->routine, x);
        if (status == DB_OK && !x->r->body) status = db_fail(db, DB_CORRUPT, 0, "not an SQL/PSM function");
        if (status != DB_OK) {
            if (x->r) run_free(x);
            db_routine_free(db, &x->routine);
            db_free(db, x);
            return status;
        }
        strcpy(x->keybuf, (*found)->name);
        x->key = x->keybuf;
        if (!call->cache) call->cache = (struct db_run *)x;
    }
    x->busy = 1;
    status = DB_OK;
    for (i = 0; status == DB_OK && i < x->r->count; i++) status = assign(x, param_var(x->r, i), &args[i]);
    frame = db->frame;
    x->frame.refuses = frame_refuses(x, frame);
    db->frame = &x->frame;
    db->call_depth++;
    db->function_depth++;
    if (status == DB_OK) status = run_statement(x, x->r->body);
    db->function_depth--;
    db->call_depth--;
    db->frame = frame;
    if (status == DB_OK && !x->returned)
        status = fail_state(x, "2F005", DB_STATE, "function executed no return statement");
    if (status == DB_OK && x->result.type != DB_NULL) status = db_copy_cell(db, &call->result, &x->result, out);
    x->busy = 0;
    if ((struct db_run *)x != call->cache) {
        run_free(x);
        db_routine_free(db, &x->routine);
        db_value_release(db, &x->result);
        db_free(db, x);
    }
    return status;
}

/* A table function with an SQL/PSM body (RETURNS TABLE): the routine runs
 * with the call's arguments, each row it returns going to sink. */
db_status_t db_table_function_run(db_stmt_t *s, db_call_t *call, db_value_t *args,
                                  db_status_t (*sink)(void *user, const db_value_t *values), void *user)
{
    db_t *db;
    db_table_t **found;
    const char *key;
    run_t *x;
    db_frame_t *frame;
    db_status_t status;
    size_t i;
    db = s->db;
    if (db->call_depth >= 32) return db_fail(db, DB_LIMIT, 0, "routine calls nest too deeply");
    x = (run_t *)call->cache;
    if (x && !x->busy) run_reset(x);
    else {
        key = call->name;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        if (!found || !db_is_function(*found) || db_is_procedure(*found))
            return db_fail(db, DB_NOT_FOUND, 0, "unknown function");
        x = (run_t *)db_calloc(db, 1, sizeof(*x));
        if (!x) return db_alloc_error(db);
        status = run_new(db, (*found)->name, (*found)->view_text, &x->routine, x);
        if (status == DB_OK && (!x->r->body || !x->r->table))
            status = db_fail(db, DB_CORRUPT, 0, "not an SQL/PSM table function");
        if (status != DB_OK) {
            if (x->r) run_free(x);
            db_routine_free(db, &x->routine);
            db_free(db, x);
            return status;
        }
        strcpy(x->keybuf, (*found)->name);
        x->key = x->keybuf;
        if (!call->cache) call->cache = (struct db_run *)x;
    }
    x->busy = 1;
    x->sink = sink;
    x->sink_user = user;
    status = DB_OK;
    for (i = 0; status == DB_OK && i < x->r->count; i++) status = assign(x, param_var(x->r, i), &args[i]);
    frame = db->frame;
    x->frame.refuses = frame_refuses(x, frame);
    db->frame = &x->frame;
    db->call_depth++;
    db->function_depth++;
    if (status == DB_OK) status = run_statement(x, x->r->body);
    db->function_depth--;
    db->call_depth--;
    db->frame = frame;
    x->sink = NULL;
    x->sink_user = NULL;
    x->busy = 0;
    if ((struct db_run *)x != call->cache) {
        run_free(x);
        db_routine_free(db, &x->routine);
        db_value_release(db, &x->result);
        db_free(db, x);
    }
    return status;
}

/* ---- trigger procedures ------------------------------------------------- */

/* A PL/pgSQL trigger function, as the procedure trigger.c makes of it for
 * one trigger: parsed once per triggering statement, run per row. */
struct db_trigger_routine {
    run_t x;
};

void db_trigger_routine_free(db_t *db, db_trigger_routine_t *t)
{
    if (!t) return;
    if (t->x.r) run_free(&t->x);
    db_routine_free(db, &t->x.routine);
    db_value_release(db, &t->x.result);
    db_free(db, t);
}

void db_trigger_routine_reset(db_t *db, db_trigger_routine_t *t)
{
    db_psm_t *n;
    if (!t || !t->x.r) return;
    for (n = t->x.r->nodes; n; n = n->chain) {
        if (n->stmt) {
            db_reset(n->stmt);
            db_clear_bindings(n->stmt);
        }
        if (n->using) db_reset(n->using);
    }
    run_reset(&t->x);
    db_result_sets_free(db, t->x.results);
    t->x.results = NULL;
    t->x.busy = 0;
}

db_status_t db_trigger_routine_new(db_t *db, const char *key, const char *text, db_trigger_routine_t **out)
{
    db_trigger_routine_t *t;
    db_status_t status;
    *out = NULL;
    t = (db_trigger_routine_t *)db_calloc(db, 1, sizeof(*t));
    if (!t) return db_alloc_error(db);
    status = run_new(db, NULL, text, &t->x.routine, &t->x);
    if (status == DB_OK && !t->x.r->body) status = db_fail(db, DB_CORRUPT, 0, "not an SQL/PSM procedure");
    if (status != DB_OK) {
        db_trigger_routine_free(db, t);
        return status;
    }
    if (key && strlen(key) < sizeof(t->x.keybuf)) {
        strcpy(t->x.keybuf, key);
        t->x.key = t->x.keybuf;
    }
    *out = t;
    return DB_OK;
}

db_status_t db_trigger_routine_run(db_t *db, db_trigger_routine_t *t, db_value_t *values, size_t count,
                                   int reads_only)
{
    run_t *x;
    db_frame_t *frame;
    db_status_t status;
    size_t i;
    x = &t->x;
    if (db->call_depth >= 32) return db_fail(db, DB_LIMIT, 0, "routine calls nest too deeply");
    if (x->busy) return db_fail(db, DB_LIMIT, 0, "a trigger function runs again while it runs");
    run_reset(x);
    x->busy = 1;
    status = DB_OK;
    for (i = 0; status == DB_OK && i < x->r->count && i < count; i++)
        if (x->r->modes[i] != 2) status = assign(x, param_var(x->r, i), &values[i]);
    frame = db->frame;
    /* A BEFORE trigger changes data, not the schema, as the change it comes
     * before is under way (PostgreSQL's may change both; a trigger in SQL's
     * form changes neither); an AFTER trigger below one, what it allows. */
    if (reads_only)
        x->frame.refuses = frame && frame->refuses == DB_FRAME_LEFTOVERS ? DB_FRAME_LEFTOVERS : DB_FRAME_BEFORE;
    else
        x->frame.refuses = frame && (frame->refuses == DB_FRAME_BEFORE || frame->refuses == DB_FRAME_DURING ||
                                     frame->refuses == DB_FRAME_SCHEMA || frame->refuses == DB_FRAME_LEFTOVERS) ?
                           frame->refuses : 0;
    db->frame = &x->frame;
    db->call_depth++;
    if (reads_only) db->function_depth++;
    if (status == DB_OK) status = run_statement(x, x->r->body);
    if (status == DB_OK && x->control == EXITING) x->control = 0;
    if (reads_only) db->function_depth--;
    db->call_depth--;
    db->frame = frame;
    for (i = 0; status == DB_OK && i < x->r->count && i < count; i++)
        if (x->r->modes[i] != 1) values[i] = x->frame.values[param_var(x->r, i)->slot];
    x->busy = 0;
    return status;
}
