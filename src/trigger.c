#include "internal.h"
#include <stdio.h>

/* Triggers run as ordinary prepared statements. Each reference to a row
 * variable (NEW.c, OLD.c) is rewritten as CAST(? AS type), bound per row;
 * transition tables are private tables visible by name while a trigger's
 * statements are compiled. A triggering statement collects the catalog's
 * triggers once, prepares each trigger the first time it fires and frees
 * everything when it finishes. A trigger that executes a PL/pgSQL trigger
 * function runs it as an SQL/PSM procedure made for the trigger's table:
 * TG_OP, its result and the columns of NEW and OLD it reads are its
 * parameters, the other TG_ values written in (plpgsql.c). */

typedef struct step_run {
    db_stmt_t *stmt;
    unsigned short *map;
    size_t params;
    size_t target;
} step_run_t;

typedef struct trigger_run {
    struct trigger_run *next;
    const char *name;                 /* The catalog entry's name. */
    db_table_t *entry, *subject;
    char *text;
    db_trigger_def_t *def;
    int prepared;
    db_stmt_t *when;
    unsigned short *when_map;
    size_t when_params;
    step_run_t steps[DB_MAX_TRIGGER_STEPS];
    db_table_t *transition[2];        /* OLD TABLE, NEW TABLE */
    db_transition_t scope[2];
    db_trigger_routine_t *routine;    /* EXECUTE FUNCTION's, as a procedure. */
    char *routine_text;
    char **argv;                      /* Its arguments: TG_ARGV. */
    size_t nargs;
    size_t routine_params;            /* TG_OP, the result, then columns: */
    unsigned short routine_map[2 * DB_MAX_COLUMNS];    /* side * DB_MAX_COLUMNS + column, side 1 NEW. */
    int skipped;                      /* A BEFORE row trigger's RETURN NULL. */
    int fresh;                        /* This statement loaded it (1) or prepared it (2). */
} trigger_run_t;

struct db_trigger_set {
    trigger_run_t *runs;              /* Every trigger of the catalog, in firing order. */
    int busy;                         /* A statement uses the session's kept set. */
    int replica;                      /* The statement's session_replication_role is replica. */
    /* What its statements were prepared under (db_trigger_finish). */
    unsigned long ddl, resolution, auth, rls;
    long language;
};

db_table_t *db_transition_table(const db_t *db, const char *name)
{
    const db_transition_t *t;
    for (t = db->transitions; t; t = t->next)
        if (!strcmp(t->name, name)) return t->table;
    return NULL;
}

/* A run as it was before it was prepared: loaded, or (unload) not even
 * that. A failed statement leaves what it loaded or prepared so. */
static void unprepare(db_t *db, trigger_run_t *r)
{
    size_t i;
    db_finalize(r->when);
    r->when = NULL;
    db_free(db, r->when_map);
    r->when_map = NULL;
    r->when_params = 0;
    for (i = 0; r->def && i < r->def->step_count; i++) {
        db_finalize(r->steps[i].stmt);
        db_free(db, r->steps[i].map);
        memset(&r->steps[i], 0, sizeof(r->steps[i]));
    }
    /* The procedure's statements read the transition tables: before them. */
    db_trigger_routine_free(db, r->routine);
    r->routine = NULL;
    db_table_destroy(db, r->transition[0]);
    db_table_destroy(db, r->transition[1]);
    r->transition[0] = r->transition[1] = NULL;
    memset(r->scope, 0, sizeof(r->scope));
    db_free(db, r->routine_text);
    r->routine_text = NULL;
    for (i = 0; i < r->nargs; i++) db_free(db, r->argv[i]);
    db_free(db, r->argv);
    r->argv = NULL;
    r->nargs = r->routine_params = 0;
    r->prepared = 0;
}

static void unload(db_t *db, trigger_run_t *r)
{
    unprepare(db, r);
    db_free(db, r->def);
    r->def = NULL;
    db_free(db, r->text);
    r->text = NULL;
}

static void run_free(db_t *db, trigger_run_t *r)
{
    unload(db, r);
    db_free(db, r);
}

/* The trigger's name as it is shown: its key without a table's @name. */
static void shown_name(const char *key, char *out, size_t room)
{
    size_t n;
    n = db_schema_length(key);
    n = n ? n + 1 + db_trigger_name_length(key) : db_trigger_name_length(key);
    if (n >= room) n = room - 1;
    memcpy(out, key, n);
    out[n] = '\0';
}

static void trigger_error(db_t *db, const trigger_run_t *r)
{
    char name[80];
    shown_name(r->name, name, sizeof(name));
    db_prefix_error(db, "trigger", name, 0);
}

void db_trigger_set_free(db_t *db, struct db_trigger_set *set)
{
    trigger_run_t *r;
    if (!set) return;
    while (set->runs) {
        r = set->runs;
        set->runs = r->next;
        run_free(db, r);
    }
    db_free(db, set);
}

static db_status_t run_new(db_t *db, db_table_t *entry, trigger_run_t **out)
{
    trigger_run_t *r;
    const char *subject;
    db_table_t **found;
    *out = NULL;
    r = (trigger_run_t *)db_calloc(db, 1, sizeof(*r));
    if (!r) return db_alloc_error(db);
    r->name = entry->name;
    r->entry = entry;
    subject = ((db_column_t *)ds_vec_at(&entry->columns, 0))->name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &subject);
    r->subject = found ? *found : NULL;
    *out = r;
    return DB_OK;
}

/* A trigger's definition is read once it may fire. */
static db_status_t loaded(db_t *db, trigger_run_t *r)
{
    db_status_t status;
    if (r->def) return DB_OK;
    r->text = db_copy(db, r->entry->view_text, strlen(r->entry->view_text));
    r->def = (db_trigger_def_t *)db_calloc(db, 1, sizeof(*r->def));
    status = !r->text || !r->def ? db_alloc_error(db) : db_trigger_parse(db, r->text, r->def);
    if (status != DB_OK) {
        unload(db, r);
        return status;
    }
    r->fresh |= 1;
    return DB_OK;
}

/* A stored trigger's creation order: the number in the comment after
 * TRIGGER, 0 for a trigger stored before there was one. A letter after
 * the number is its state (db_trigger_state). */
unsigned long db_trigger_order(const char *text)
{
    unsigned long n;
    size_t i;
    if (strncmp(text, "TRIGGER /*", 10)) return 0;
    n = 0;
    for (i = 10; text[i] >= '0' && text[i] <= '9' && n < 100000000UL; i++) n = n * 10 + (unsigned long)(text[i] - '0');
    if (text[i] == 'D' || text[i] == 'R' || text[i] == 'A') i++;
    return text[i] == '*' ? n : 0;
}

/* PostgreSQL's tgenabled of a stored trigger: 'O' as it was made, 'D'
 * disabled, 'R' firing only for session_replication_role replica, 'A'
 * always (ALTER TABLE ... {DISABLE | ENABLE [REPLICA | ALWAYS]} TRIGGER):
 * the letter after its order. */
int db_trigger_state(const char *text)
{
    size_t i;
    if (strncmp(text, "TRIGGER /*", 10)) return 'O';
    for (i = 10; text[i] >= '0' && text[i] <= '9'; i++) {}
    return (text[i] == 'D' || text[i] == 'R' || text[i] == 'A') && text[i + 1] == '*' ? text[i] : 'O';
}

int db_replica_role(db_t *db)
{
    const char *role;
    role = db_custom_get(db, "session_replication_role", 24);
    return role && !strcmp(role, "replica");
}

/* Whether a trigger of the state fires: an 'O' one unless the session
 * is a replica's, an 'R' one only then, an 'A' one always. */
static int state_fires(int state, int replica)
{
    return state == 'A' || (state == 'O' && !replica) || (state == 'R' && replica);
}

static int fires_now(const struct db_trigger_set *set, const db_table_t *entry)
{
    return state_fires(db_trigger_state(entry->view_text), set->replica);
}

/* One past the latest trigger's creation order. */
unsigned long db_trigger_next_order(db_t *db)
{
    size_t cursor;
    const void *key;
    void *entry;
    unsigned long latest, n;
    latest = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        const db_table_t *t;
        t = *(db_table_t **)entry;
        if (!db_is_trigger(t)) continue;
        n = db_trigger_order(t->view_text);
        if (n > latest) latest = n;
    }
    return latest + 1;
}

/* Whether a fires before b: creation order, then name for triggers
 * stored without one. */
static int fires_before(const trigger_run_t *a, const trigger_run_t *b)
{
    unsigned long x, y;
    x = db_trigger_order(a->entry->view_text);
    y = db_trigger_order(b->entry->view_text);
    return x != y ? x < y : strcmp(a->name, b->name) < 0;
}

/* Every trigger of the catalog, in the order they fire in. */
static db_status_t collect(db_t *db, struct db_trigger_set **out)
{
    struct db_trigger_set *set;
    trigger_run_t *r, **at;
    size_t cursor;
    const void *key;
    void *entry;
    db_table_t *t;
    db_status_t status;
    *out = NULL;
    set = (struct db_trigger_set *)db_calloc(db, 1, sizeof(*set));
    if (!set) return db_alloc_error(db);
    cursor = 0;
    status = DB_OK;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        t = *(db_table_t **)entry;
        if (!db_is_trigger(t)) continue;
        status = run_new(db, t, &r);
        if (status != DB_OK) break;
        for (at = &set->runs; *at && fires_before(*at, r); at = &(*at)->next) {}
        r->next = *at;
        *at = r;
    }
    if (status != DB_OK || !set->runs) {
        if (status == DB_OK) db->has_triggers = 0;
        db_trigger_set_free(db, set);
        return status;
    }
    *out = set;
    return DB_OK;
}

static int result_type(const db_stmt_t *s)
{
    const db_projection_t *p;
    p = (const db_projection_t *)ds_vec_at((ds_vec_t *)&s->projections, 0);
    return s->values_query ? p->values_type : p->program->type;
}

static int column_index(const db_table_t *t, const char *name)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i))->name, name)) return (int)i;
    return -1;
}

static db_status_t transition_table(db_t *db, const db_table_t *t, const char *name, db_table_t **out)
{
    db_column_t columns[DB_MAX_COLUMNS];
    size_t i, width;
    width = ds_vec_size(&t->columns);
    for (i = 0; i < width; i++) {
        columns[i] = *(db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        columns[i].primary = columns[i].not_null = columns[i].has_default = columns[i].clock_default = 0;
        columns[i].domain = NULL;
        columns[i].domain_default = 0;
        db_value_clear(&columns[i].default_value);
    }
    return db_make_table(db, name, columns, width, out);
}

static db_status_t prepare_sql(db_t *db, trigger_run_t *r, size_t start, size_t end, const char *prefix,
                               const char *suffix, db_stmt_t **stmt, unsigned short **map, size_t *count)
{
    char *sql;
    db_status_t status;
    status = db_trigger_rewrite(db, r->def, r->subject, r->text, start, end, prefix, suffix, &sql, map, count);
    if (status != DB_OK) return status;
    status = db_prepare(db, sql, stmt);
    db_free(db, sql);
    return status;
}

/* Compile the trigger's condition and statements, with its transition
 * tables in scope, and check what each kind of trigger may do. */
static db_status_t prepare_steps(db_t *db, trigger_run_t *r);

/* The function EXECUTE FUNCTION names, in the trigger's schema first:
 * the overload that is a PL/pgSQL trigger function, else the first. */
static db_table_t *trigger_function(db_t *db, const char *name, int *is_trigger)
{
    char key[200], overload[240];
    const char *schema, *k;
    db_table_t **found, *first;
    unsigned n;
    int pass;
    *is_trigger = 0;
    first = NULL;
    for (pass = 0; pass < 2; pass++) {
        schema = pass ? NULL : db_name_schema(db);
        if (!pass && (strchr(name, '.') || !schema)) continue;
        if (strlen(name) > 127 || (schema && strlen(schema) > 63)) continue;
        if (schema) sprintf(key, "%.63s.%.127s", schema, name);
        else strcpy(key, name);
        for (n = 1; n <= DB_MAX_OVERLOADS; n++) {
            if (n == 1) strcpy(overload, key);
            else if (!db_overload_key(key, n, overload)) break;
            k = overload;
            found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
            if (!found) continue;
            if (!db_is_function(*found) || db_is_procedure(*found)) continue;
            if ((*found)->view_text && strstr((*found)->view_text, DB_PLPGSQL_MARK)) {
                *is_trigger = 1;
                return *found;
            }
            if (!first) first = *found;
        }
        if (first) return first;
    }
    return first;
}

db_status_t db_trigger_function_user(db_t *db, const char *key, const char **trigger)
{
    db_trigger_def_t *def;
    db_table_t **found, *t, *f;
    db_scope_t scope;
    db_status_t status;
    const void *k;
    void *entry;
    size_t cursor;
    int is_trigger;
    *trigger = NULL;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found || !(*found)->view_text || !strstr((*found)->view_text, DB_PLPGSQL_MARK)) return DB_OK;
    def = (db_trigger_def_t *)db_alloc(db, sizeof(*def));
    if (!def) return db_alloc_error(db);
    status = DB_OK;
    cursor = 0;
    while (!*trigger && ds_rh_map_next(&db->catalog, &cursor, &k, &entry)) {
        t = *(db_table_t **)entry;
        if (!db_is_trigger(t)) continue;
        status = db_trigger_parse(db, t->view_text, def);
        if (status != DB_OK) {
            /* A stored trigger that no longer reads names nothing. */
            db_clear_error(db);
            status = DB_OK;
            continue;
        }
        if (!def->routine[0]) continue;
        db_scope_enter(db, &scope, t->name);
        f = trigger_function(db, def->routine, &is_trigger);
        db_scope_leave(db, &scope);
        if (f == *found) *trigger = t->name;
    }
    db_free(db, def);
    return status;
}

/* EXECUTE FUNCTION's arguments as TG_ARGV holds them: strings' contents,
 * numbers and names as written (names lowercased unless quoted). */
static db_status_t trigger_arguments(db_t *db, trigger_run_t *r)
{
    const char *at, *end, *from;
    char *arg;
    size_t n, k;
    at = r->text + r->def->args_start;
    end = r->text + r->def->args_end;
    r->argv = (char **)db_calloc(db, (size_t)(end - at) / 2 + 1, sizeof(char *));
    if (!r->argv) return db_alloc_error(db);
    while (at < end) {
        while (at < end && (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r' || *at == ',')) at++;
        if (at == end) break;
        from = at;
        if (*at == '\'' || *at == '"') {
            char quote;
            quote = *at++;
            for (; at < end; at++)
                if (*at == quote) {
                    if (at + 1 < end && at[1] == quote) at++;
                    else break;
                }
            if (at == end) return db_fail(db, DB_CORRUPT, 0, "invalid stored trigger");
            at++;
        } else
            while (at < end && *at != ',' && *at != ' ' && *at != '\t' && *at != '\n' && *at != '\r') at++;
        arg = (char *)db_alloc(db, (size_t)(at - from) + 1);
        if (!arg) return db_alloc_error(db);
        if (*from == '\'' || *from == '"') {
            const char *c;
            for (k = 0, c = from + 1; c < at - 1; c++) {
                arg[k++] = *c;
                if (*c == *from) c++;
            }
        } else
            for (k = 0, n = 0; from + n < at; n++)
                arg[k++] = (char)(from[n] >= 'A' && from[n] <= 'Z' ? from[n] + 'a' - 'A' : from[n]);
        arg[k] = '\0';
        r->argv[r->nargs++] = arg;
    }
    return DB_OK;
}

static void put_quoted(db_sql_text_t *b, const char *name)
{
    db_sql_put(b, "\"");
    for (; *name; name++) db_sql_add(b, *name == '"' ? "\"\"" : name, *name == '"' ? 2 : 1);
    db_sql_put(b, "\"");
}

/* EXECUTE FUNCTION: the function's PL/pgSQL for this trigger's table, as
 * the text of a stored procedure, PROCEDURE (IN "tg_op" TEXT, INOUT "tg
 * return" INTEGER, [IN]OUT "new.c" type ..., IN "old.c" type ...) body. */
static db_status_t prepare_routine(db_t *db, trigger_run_t *r)
{
    db_trigger_def_t *def;
    db_plpgsql_trigger_t info;
    const char *names[DB_MAX_COLUMNS];
    char *source, *psm, schema[72], name[72];
    db_sql_text_t b;
    db_table_t *f;
    db_column_t column;
    db_status_t status;
    size_t i, n, width;
    int side, found;
    def = r->def;
    f = trigger_function(db, def->routine, &found);
    if (!f) return db_fail_state(db, "42883", DB_NOT_FOUND, 0, "the trigger's function does not exist");
    if (!found) return db_fail_state(db, "42P17", DB_TYPE, 0, "the trigger's function must return type trigger");
    found = db_plpgsql_source(db, f->view_text, &source);
    if (found < 0) return db_alloc_error(db);
    if (!found) return db_fail(db, DB_CORRUPT, 0, "invalid stored trigger function");
    status = trigger_arguments(db, r);
    if (status != DB_OK) { db_free(db, source); return status; }
    width = ds_vec_size(&r->subject->columns);
    for (i = 0; i < width; i++) names[i] = ((db_column_t *)ds_vec_at(&r->subject->columns, i))->name;
    memset(&info, 0, sizeof(info));
    info.columns = names;
    info.count = width;
    n = db_trigger_name_length(r->name);
    if (n >= sizeof(name)) n = sizeof(name) - 1;
    memcpy(name, db_bare_name(r->name), n);
    name[n] = '\0';
    info.name = name;
    info.when = def->before ? "BEFORE" : def->instead ? "INSTEAD OF" : "AFTER";
    info.level = def->row ? "ROW" : "STATEMENT";
    info.table = db_bare_name(r->subject->name);
    n = db_schema_length(r->subject->name);
    if (n && n < sizeof(schema)) {
        memcpy(schema, r->subject->name, n);
        schema[n] = '\0';
    } else strcpy(schema, "public");
    info.schema = schema;
    info.argv = (const char *const *)r->argv;
    info.nargs = r->nargs;
    status = db_plpgsql_trigger(db, source, strlen(source), &info, &psm);
    db_free(db, source);
    if (status != DB_OK) {
        db_prefix_error(db, "function", db_bare_name(f->name), 0);
        return status;
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "PROCEDURE (IN \"tg_op\" TEXT, INOUT \"tg return\" INTEGER");
    n = 0;
    for (side = 1; side >= 0; side--)
        for (i = 0; i < width; i++) {
            char name[80];
            if (!(info.used[side][i / 8] & (1 << (i % 8)))) continue;
            if (2 + n == DB_MAX_COLUMNS) {
                db_free(db, psm);
                db_free(db, b.data);
                return db_fail(db, DB_LIMIT, 0, "a trigger function reads too many columns of NEW and OLD");
            }
            column = *(db_column_t *)ds_vec_at(&r->subject->columns, i);
            column.domain = NULL;
            db_sql_put(&b, side && def->before && def->row ? ", INOUT " : ", IN ");
            sprintf(name, "%s.%.63s", side ? "new" : "old", column.name);
            put_quoted(&b, name);
            db_sql_put(&b, " ");
            db_sql_column_type(&b, &column);
            r->routine_map[n++] = (unsigned short)(side * DB_MAX_COLUMNS + i);
        }
    /* A BEFORE trigger's function changes data as PostgreSQL's may: its
     * frame keeps the schema and the tables under change (routine.c). */
    db_sql_put(&b, ") LANGUAGE PLPGSQL ");
    db_sql_put(&b, psm);
    db_free(db, psm);
    if (b.failed) {
        db_free(db, b.data);
        return db_alloc_error(db);
    }
    r->routine_text = b.data;
    r->routine_params = 2 + n;
    status = db_trigger_routine_new(db, f->name, r->routine_text, &r->routine);
    if (status != DB_OK) db_prefix_error(db, "function", db_bare_name(f->name), 0);
    return status;
}

/* A trigger's statements read names in its schema; one being validated
 * has its creator's scope already. */
static db_status_t prepare_run(db_t *db, trigger_run_t *r)
{
    db_scope_t scope;
    db_status_t status;
    if (r->prepared || !r->entry) return prepare_steps(db, r);
    db_scope_enter(db, &scope, r->entry->name);
    status = prepare_steps(db, r);
    db_scope_leave(db, &scope);
    return status;
}

static db_status_t prepare_steps(db_t *db, trigger_run_t *r)
{
    db_trigger_def_t *def;
    db_trigger_step_t *step;
    step_run_t *run;
    db_status_t status;
    size_t i;
    int side;
    if (r->prepared) return DB_OK;
    def = r->def;
    if (!r->subject) return db_fail(db, DB_NOT_FOUND, 0, "the trigger's table no longer exists");
    status = DB_OK;
    for (side = 0; side < 2 && status == DB_OK; side++) {
        const char *name;
        name = side ? def->new_table : def->old_table;
        if (!*name) continue;
        status = transition_table(db, r->subject, name, &r->transition[side]);
        if (status != DB_OK) break;
        r->scope[side].name = name;
        r->scope[side].table = r->transition[side];
        r->scope[side].next = db->transitions;
        db->transitions = &r->scope[side];
    }
    if (status == DB_OK && def->when_end > def->when_start) {
        status = prepare_sql(db, r, def->when_start, def->when_end, "SELECT (", ")", &r->when, &r->when_map,
                             &r->when_params);
        if (status == DB_OK && result_type(r->when) != DB_BOOLEAN && result_type(r->when) != DB_NULL)
            status = db_fail(db, DB_TYPE, 0, "WHEN requires a BOOLEAN condition");
    }
    if (status == DB_OK && def->routine[0]) status = prepare_routine(db, r);
    for (i = 0; status == DB_OK && i < def->step_count; i++) {
        step = &def->steps[i];
        run = &r->steps[i];
        if (step->kind == STEP_SIGNAL) continue;
        if (step->kind == STEP_SET) {
            int column, type;
            if (!def->before || !def->row || (def->events & DB_EVENT_DELETE))
                status = db_fail(db, DB_SYNTAX, 0, "only BEFORE INSERT or UPDATE row triggers set NEW columns");
            column = status == DB_OK ? column_index(r->subject, step->target) : -1;
            if (status == DB_OK && column < 0) status = db_fail(db, DB_NOT_FOUND, 0, "unknown column of NEW");
            if (status == DB_OK && db_is_generated(r->subject, (size_t)column))
                status = db_fail(db, DB_CONSTRAINT, 0, "a generated column cannot be set");
            if (status == DB_OK)
                status = prepare_sql(db, r, step->start, step->end, "SELECT (", ")", &run->stmt, &run->map,
                                     &run->params);
            if (status != DB_OK) break;
            run->target = (size_t)column;
            type = result_type(run->stmt);
            if (type != DB_NULL &&
                !db_can_store_type(type, ((db_column_t *)ds_vec_at(&r->subject->columns, run->target))->type))
                status = db_fail(db, DB_TYPE, 0, "SET value type differs from the column");
            continue;
        }
        if (def->before) {
            status = db_fail(db, DB_SYNTAX, 0, "BEFORE triggers cannot change data");
            break;
        }
        status = prepare_sql(db, r, step->start, step->end, "", "", &run->stmt, &run->map, &run->params);
        if (status == DB_OK && (run->stmt->returning || db_column_count(run->stmt)))
            status = db_fail(db, DB_SYNTAX, 0, "a trigger statement cannot return rows");
    }
    /* Leave the scope in the reverse order of entering it. */
    for (side = 1; side >= 0; side--) {
        if (db->transitions == &r->scope[side]) db->transitions = r->scope[side].next;
    }
    if (status != DB_OK) {
        unprepare(db, r);
        return status;
    }
    r->prepared = 1;
    r->fresh |= 2;
    return DB_OK;
}

static db_status_t bind_row(db_stmt_t *s, const unsigned short *map, size_t count,
                            const db_value_t *new_row, const db_value_t *old_row)
{
    db_value_t value;
    const db_value_t *row;
    size_t i;
    db_status_t status;
    for (i = 0; i < count; i++) {
        row = map[i] >= DB_MAX_COLUMNS ? old_row : new_row;
        if (row) value = row[map[i] % DB_MAX_COLUMNS];
        else db_value_clear(&value);
        status = db_bind_cell(s, i + 1, &value);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* Run a one-value SELECT; a TEXT result lives until the statement resets. */
static db_status_t single_value(db_stmt_t *s, db_value_t *out)
{
    const db_batch_t *b;
    db_status_t status;
    db_value_clear(out);
    status = db_raw_bits(s, DB_RAW_REALS | DB_RAW_VALUES);
    if (status == DB_OK) status = db_execute(s);
    if (status != DB_OK) return status;
    status = db_next(s, &b);
    if (status == DB_ROW) return db_vector_cell(s->db, &b->columns[0], 0, out);
    return status == DB_DONE ? DB_OK : status;
}

/* A PL/pgSQL trigger function's firing. Its result decides a BEFORE row
 * trigger's row: NEW as the function left it, OLD's values, or none
 * (r->skipped); the others' result is not read. */
static db_status_t fire_routine(db_t *db, trigger_run_t *r, int event, const db_value_t *old_row,
                                db_value_t *new_row)
{
    db_value_t values[DB_MAX_COLUMNS];
    db_trigger_def_t *def;
    db_column_t *column;
    const char *op;
    db_status_t status;
    size_t i, n, width;
    long result;
    int side;
    def = r->def;
    n = r->routine_params;
    op = event == DB_EVENT_INSERT ? "INSERT" : event == DB_EVENT_UPDATE ? "UPDATE" : "DELETE";
    db_value_clear(&values[0]);
    values[0].type = DB_TEXT;
    values[0].u.basic.text.data = (char *)op;
    values[0].u.basic.text.size = strlen(op);
    db_value_clear(&values[1]);
    values[1].type = DB_INTEGER;
    values[1].u.basic.integer = 3;
    for (i = 2; i < n; i++) {
        const db_value_t *row;
        row = r->routine_map[i - 2] >= DB_MAX_COLUMNS ? new_row : old_row;
        if (row) values[i] = row[r->routine_map[i - 2] % DB_MAX_COLUMNS];
        else db_value_clear(&values[i]);
    }
    /* Its statements, compiled as they first run, see the transition tables. */
    for (side = 0; side < 2; side++)
        if (r->transition[side]) {
            r->scope[side].next = db->transitions;
            db->transitions = &r->scope[side];
        }
    status = db_trigger_routine_run(db, r->routine, values, n, def->before);
    for (side = 1; side >= 0; side--)
        if (r->transition[side] && db->transitions == &r->scope[side]) db->transitions = r->scope[side].next;
    if (status != DB_OK) return status;
    result = values[1].type == DB_NULL ? 0 : values[1].u.basic.integer;
    if (result == 3)
        return db_fail_state(db, "2F005", DB_STATE, 0, "control reached end of trigger procedure without RETURN");
    if (!def->before || !def->row) return DB_OK;
    /* NEW is null in a DELETE trigger, OLD in an INSERT trigger. */
    if (result == 0 || (result == 2 && !old_row) || (result == 1 && !new_row)) {
        r->skipped = 1;
        return DB_OK;
    }
    if (!new_row) return DB_OK;
    width = ds_vec_size(&r->subject->columns);
    for (i = 0; i < (result == 2 ? width : n - 2); i++) {
        db_value_t cell;
        const db_value_t *from;
        size_t c;
        if (result == 2) {
            c = i;
            from = &old_row[c];
        } else {
            if (r->routine_map[i] < DB_MAX_COLUMNS) continue;
            c = r->routine_map[i] % DB_MAX_COLUMNS;
            from = &values[i + 2];
        }
        /* Generated columns are computed after BEFORE triggers. */
        if (db_is_generated(r->subject, c)) continue;
        column = (db_column_t *)ds_vec_at(&r->subject->columns, c);
        db_value_clear(&cell);
        if (from->type != DB_NULL) {
            status = db_copy_cell(db, column, from, &cell);
            if (status != DB_OK) return status;
        }
        db_value_release(db, &new_row[c]);
        new_row[c] = cell;
    }
    return DB_OK;
}

static db_status_t fire_steps(db_t *db, trigger_run_t *r, const db_value_t *old_row, db_value_t *new_row);

/* One firing: the condition, then the body, which pg_trigger_depth()
 * counts (not the condition, as in PostgreSQL). */
static db_status_t fire(db_t *db, trigger_run_t *r, int event, const db_value_t *old_row, db_value_t *new_row)
{
    db_value_t value;
    db_frame_t *frame;
    db_status_t status;
    unsigned short changing;
    if (r->when) {
        status = bind_row(r->when, r->when_map, r->when_params, new_row, old_row);
        if (status == DB_OK) status = single_value(r->when, &value);
        db_reset(r->when);
        if (status != DB_OK) return status;
        if (value.type != DB_BOOLEAN || !value.u.basic.integer) return DB_OK;
    }
    db_trigger_depth_add(db, 1);
    /* An AFTER or INSTEAD OF trigger runs when the change it follows is
     * made (or is the change): in the frame the change runs over, where
     * a function it calls may change data, as the trigger may. */
    changing = db->changing;
    frame = db->frame;
    if (!r->def->before) {
        db->changing = 0;
        while (db->frame && db->frame->change) db->frame = db->frame->over;
    }
    status = r->routine ? fire_routine(db, r, event, old_row, new_row) : fire_steps(db, r, old_row, new_row);
    db->changing = changing;
    db->frame = frame;
    db_trigger_depth_add(db, -1);
    return status;
}

/* The trigger's statements in order. A SET sees the assignments before it. */
static db_status_t fire_steps(db_t *db, trigger_run_t *r, const db_value_t *old_row, db_value_t *new_row)
{
    db_trigger_def_t *def;
    step_run_t *run;
    db_value_t value;
    db_status_t status;
    size_t i;
    def = r->def;
    for (i = 0; i < def->step_count; i++) {
        run = &r->steps[i];
        if (def->steps[i].kind == STEP_SIGNAL) {
            char message[192];
            sprintf(message, "%s (SQLSTATE %s)", def->steps[i].message, def->steps[i].sqlstate);
            return db_fail_state(db, def->steps[i].sqlstate, DB_CONSTRAINT, 0, message);
        }
        status = bind_row(run->stmt, run->map, run->params, new_row, old_row);
        if (status != DB_OK) return status;
        if (def->steps[i].kind == STEP_SET) {
            db_value_t cell;
            db_value_clear(&cell);
            status = single_value(run->stmt, &value);
            if (status == DB_OK)
                status = db_copy_cell(db, (db_column_t *)ds_vec_at(&r->subject->columns, run->target), &value, &cell);
            db_reset(run->stmt);
            if (status != DB_OK) return status;
            db_value_release(db, &new_row[run->target]);
            new_row[run->target] = cell;
            continue;
        }
        status = db_execute(run->stmt);
        db_reset(run->stmt);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static int fires_for_columns(const db_trigger_def_t *def, const db_table_t *t, const unsigned char *assigned)
{
    size_t i;
    int column;
    if (!def->column_count || !assigned) return 1;
    for (i = 0; i < DB_MAX_COLUMNS / 8 && !assigned[i]; i++) {}
    if (i == DB_MAX_COLUMNS / 8) return 1;      /* Columns unknown: any. */
    for (i = 0; i < def->column_count; i++) {
        column = column_index(t, def->columns[i]);
        if (column >= 0 && (assigned[column / 8] & (1 << (column % 8)))) return 1;
    }
    return 0;
}

/* The statement's own events and, for UPDATE, its SET columns. */
static int statement_events(const db_stmt_t *s, unsigned char *assigned)
{
    size_t i;
    int events;
    memset(assigned, 0, DB_MAX_COLUMNS / 8);
    /* FOR PORTION OF inserts the rows' leftovers, and may narrow the period. */
    events = s->portion_name ? DB_EVENT_INSERT : 0;
    if (s->kind == ST_DELETE) return events | DB_EVENT_DELETE;
    if (s->kind == ST_UPDATE) {
        for (i = 0; i < ds_vec_size(&s->targets); i++) {
            size_t c;
            c = ((db_target_t *)ds_vec_at((ds_vec_t *)&s->targets, i))->column;
            assigned[c / 8] |= (unsigned char)(1 << (c % 8));
        }
        if (s->portion_name) {
            assigned[s->table->period_start / 8] |= (unsigned char)(1 << (s->table->period_start % 8));
            assigned[s->table->period_end / 8] |= (unsigned char)(1 << (s->table->period_end % 8));
        }
        return events | DB_EVENT_UPDATE;
    }
    if (s->kind == ST_INSERT) {
        const db_upsert_set_t *a;
        events = DB_EVENT_INSERT;
        if (s->upsert) events |= DB_EVENT_UPDATE;
        for (a = s->upsert; a; a = a->next) assigned[a->dst / 8] |= (unsigned char)(1 << (a->dst % 8));
        return events;
    }
    return db_merge_events(s, assigned);
}

/* Whether one of the view's triggers is INSTEAD OF the event. */
int db_view_instead(db_t *db, const char *view, int event, db_status_t *status)
{
    db_trigger_def_t *def;
    db_table_t *t;
    size_t cursor;
    const void *key;
    void *entry;
    int found;
    *status = DB_OK;
    def = NULL;
    found = 0;
    cursor = 0;
    while (!found && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        t = *(db_table_t **)entry;
        if (!db_is_trigger(t) || strcmp(((db_column_t *)ds_vec_at(&t->columns, 0))->name, view) ||
            !state_fires(db_trigger_state(t->view_text), db_replica_role(db)))
            continue;
        if (!def && !(def = (db_trigger_def_t *)db_alloc(db, sizeof(*def)))) {
            *status = db_alloc_error(db);
            break;
        }
        *status = db_trigger_parse(db, t->view_text, def);
        if (*status != DB_OK) break;
        found = def->instead && (def->events & event);
    }
    db_free(db, def);
    return found;
}

/* A row of the view the statement changes: its INSTEAD OF triggers for
 * the event, in name order. */
db_status_t db_trigger_instead(db_stmt_t *s, int event, const db_value_t *old_row, db_value_t *new_row)
{
    trigger_run_t *r;
    db_status_t status;
    for (r = s->triggers->runs; r; r = r->next) {
        if (r->subject != s->view_table || !fires_now(s->triggers, r->entry)) continue;
        status = loaded(s->db, r);
        if (status != DB_OK) return status;
        if (!r->def->instead || !(r->def->events & event)) continue;
        status = prepare_run(s->db, r);
        if (status == DB_OK) status = fire(s->db, r, event, old_row, new_row);
        if (status != DB_OK) {
            trigger_error(s->db, r);
            return status;
        }
    }
    return DB_OK;
}

/* The events a statement trigger fires for: those of its events the
 * statement's clauses can cause (an upsert's INSERT and UPDATE, MERGE's),
 * UPDATE when its SET names one of the trigger's UPDATE OF columns. */
static int statement_fires(const trigger_run_t *r, int events, const unsigned char *assigned)
{
    events &= r->def->events;
    if ((events & DB_EVENT_UPDATE) && !fires_for_columns(r->def, r->subject, assigned)) events &= ~DB_EVENT_UPDATE;
    return events;
}

/* A statement trigger fires once for each of those events, as
 * PostgreSQL's do: INSERT, UPDATE, DELETE before the statement, DELETE,
 * UPDATE, INSERT after it. */
static db_status_t fire_statement(db_t *db, trigger_run_t *r, int events, int before)
{
    static const int order[2][3] = { { DB_EVENT_DELETE, DB_EVENT_UPDATE, DB_EVENT_INSERT },
                                     { DB_EVENT_INSERT, DB_EVENT_UPDATE, DB_EVENT_DELETE } };
    db_status_t status;
    int i;
    for (i = 0; i < 3; i++) {
        if (!(events & order[before != 0][i])) continue;
        status = fire(db, r, order[before != 0][i], NULL, NULL);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

db_status_t db_trigger_statement(db_stmt_t *s, int before)
{
    trigger_run_t *r;
    unsigned char assigned[DB_MAX_COLUMNS / 8];
    db_status_t status;
    int events, fired;
    if (!s->triggers) return DB_OK;
    events = statement_events(s, assigned);
    for (r = s->triggers->runs; r; r = r->next) {
        if (r->subject != s->table || !fires_now(s->triggers, r->entry)) continue;
        status = loaded(s->db, r);
        if (status != DB_OK) return status;
        if (r->def->row || r->def->before != before) continue;
        fired = statement_fires(r, events, assigned);
        if (!fired) continue;
        status = prepare_run(s->db, r);
        if (status == DB_OK) status = fire_statement(s->db, r, fired, before);
        if (status != DB_OK) {
            trigger_error(s->db, r);
            return status;
        }
    }
    return DB_OK;
}

static db_status_t before_row(db_stmt_t *s, int event, const unsigned char *assigned, const db_value_t *old_row,
                              db_value_t *new_row, int can_skip)
{
    trigger_run_t *r;
    db_status_t status;
    if (!s->triggers) return DB_OK;
    for (r = s->triggers->runs; r; r = r->next) {
        if (r->subject != s->table || !fires_now(s->triggers, r->entry)) continue;
        status = loaded(s->db, r);
        if (status != DB_OK) return status;
        if (!r->def->row || !r->def->before || !(r->def->events & event)) continue;
        if (event == DB_EVENT_UPDATE && !fires_for_columns(r->def, r->subject, assigned)) continue;
        status = prepare_run(s->db, r);
        r->skipped = 0;
        if (status == DB_OK) status = fire(s->db, r, event, old_row, new_row);
        if (status == DB_OK && r->skipped) {
            r->skipped = 0;
            if (can_skip) return DB_DONE;
            status = db_fail_state(s->db, "0A000", DB_UNSUPPORTED, 0,
                                   "a BEFORE trigger cannot skip a row of this statement yet (RETURN NULL)");
        }
        if (status != DB_OK) {
            trigger_error(s->db, r);
            return status;
        }
    }
    return DB_OK;
}

db_status_t db_trigger_before_row(db_stmt_t *s, int event, const unsigned char *assigned,
                                  const db_value_t *old_row, db_value_t *new_row)
{
    return before_row(s, event, assigned, old_row, new_row, 0);
}

db_status_t db_trigger_before_row_skip(db_stmt_t *s, int event, const unsigned char *assigned,
                                       const db_value_t *old_row, db_value_t *new_row)
{
    return before_row(s, event, assigned, old_row, new_row, 1);
}

static int entry_event(const db_change_t *e)
{
    return e->kind == ST_INSERT ? DB_EVENT_INSERT : e->kind == ST_UPDATE ? DB_EVENT_UPDATE :
           e->kind == ST_DELETE ? DB_EVENT_DELETE : 0;
}

static size_t entry_rows(const db_change_t *e)
{
    return e->kind == ST_INSERT ? e->count : ds_vec_size((ds_vec_t *)&e->items);
}

/* The OLD and NEW rows of an entry's i-th change. */
static void entry_row(const db_change_t *e, size_t i, db_value_t **old_row, db_value_t **new_row)
{
    const db_edit_t *edit;
    *old_row = *new_row = NULL;
    if (e->kind == ST_INSERT) {
        /* The transaction's own rows: never evicted (evict.c). */
        *new_row = ds_vec_size((ds_vec_t *)&e->items) ? *(db_value_t **)ds_vec_at((ds_vec_t *)&e->items, i) :
                   db_slot(e->table, e->first + i)->stored;
        return;
    }
    edit = (const db_edit_t *)ds_vec_at((ds_vec_t *)&e->items, i);
    *old_row = edit->before;
    if (e->kind == ST_UPDATE) *new_row = edit->after;
}

static db_status_t fill_transitions(db_t *db, trigger_run_t *r, size_t mark, size_t end)
{
    db_change_t *e;
    db_value_t *rows[2], *copy;
    db_row_slot_t slot;
    db_table_t *t;
    size_t i, j, k, width;
    int side;
    db_status_t status;
    width = ds_vec_size(&r->subject->columns);
    for (side = 0; side < 2; side++) {
        t = r->transition[side];
        if (!t) continue;
        for (i = 0; i < ds_vec_size(&t->rows); i++) db_row_destroy(db, db_slot(t, i)->stored, width);
        ds_vec_clear(&t->rows);
        t->last_id = 0;
        for (i = mark; i < end; i++) {
            e = (db_change_t *)ds_vec_at(&db->journal, i);
            if (e->table != r->subject || !(entry_event(e) & r->def->events)) continue;
            for (j = 0; j < entry_rows(e); j++) {
                entry_row(e, j, &rows[0], &rows[1]);
                if (!rows[side]) continue;
                copy = (db_value_t *)db_calloc(db, width, sizeof(*copy));
                if (!copy) return db_alloc_error(db);
                for (k = 0; k < width; k++) {
                    status = db_copy_cell(db, (db_column_t *)ds_vec_at(&t->columns, k), &rows[side][k], &copy[k]);
                    if (status != DB_OK) { db_row_destroy(db, copy, width); return status; }
                }
                slot.stored = copy;
                slot.id = ++t->last_id;
                if (ds_vec_push(&t->rows, &slot) != DS_OK) {
                    db_row_destroy(db, copy, width);
                    return db_alloc_error(db);
                }
            }
        }
    }
    return DB_OK;
}

/* AFTER triggers in name order: a row trigger for every row its table's
 * entries since mark changed, including referential actions, and a
 * statement trigger once for the statement's own table. Statements the
 * triggers run add entries after `end`; they fired their own triggers. */
db_status_t db_trigger_after(db_stmt_t *s, size_t mark)
{
    db_t *db;
    trigger_run_t *r;
    db_change_t *e;
    db_value_t *old_row, *new_row;
    unsigned char assigned[DB_MAX_COLUMNS / 8];
    size_t end, i, j, count;
    db_status_t status;
    int events;
    if (!s->triggers) return DB_OK;
    db = s->db;
    end = ds_vec_size(&db->journal);
    events = statement_events(s, assigned);
    status = DB_OK;
    for (r = s->triggers->runs; r && status == DB_OK; r = r->next) {
        if (!r->subject || !fires_now(s->triggers, r->entry)) continue;
        for (i = mark; i < end; i++)
            if (((db_change_t *)ds_vec_at(&db->journal, i))->table == r->subject) break;
        if (i == end && r->subject != s->table) continue;
        status = loaded(db, r);
        if (status != DB_OK) break;
        if (r->def->before) continue;
        if (!r->def->row) {
            int fired;
            fired = r->subject == s->table ? statement_fires(r, events, assigned) : 0;
            if (!fired) continue;
            status = prepare_run(db, r);
            if (status == DB_OK) status = fill_transitions(db, r, mark, end);
            if (status == DB_OK) status = fire_statement(db, r, fired, 0);
        } else {
            int first;
            first = 1;
            for (i = mark; i < end && status == DB_OK; i++) {
                e = (db_change_t *)ds_vec_at(&db->journal, i);
                if (e->table != r->subject || !(entry_event(e) & r->def->events)) continue;
                if (e->kind == ST_UPDATE && !fires_for_columns(r->def, r->subject, e->assigned)) continue;
                if (first) {
                    status = prepare_run(db, r);
                    if (status == DB_OK) status = fill_transitions(db, r, mark, end);
                    first = 0;
                    /* Preparing can grow the journal too. */
                    e = (db_change_t *)ds_vec_at(&db->journal, i);
                }
                count = entry_rows(e);
                for (j = 0; status == DB_OK && j < count; j++) {
                    if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
                    /* Firing appends to the journal, which may move: find the entry again. */
                    e = (db_change_t *)ds_vec_at(&db->journal, i);
                    entry_row(e, j, &old_row, &new_row);
                    status = fire(db, r, entry_event(e), old_row, new_row);
                }
            }
        }
        if (status != DB_OK && status != DB_CANCELLED) trigger_error(db, r);
    }
    return status;
}

int db_trigger_before_function(db_stmt_t *s)
{
    trigger_run_t *r;
    if (!s->triggers) return 0;
    for (r = s->triggers->runs; r; r = r->next) {
        if (r->subject != s->table) continue;
        if (loaded(s->db, r) != DB_OK) return -1;
        if (r->def->before && r->def->row && r->def->routine[0]) return 1;
    }
    return 0;
}

/* The statement's table has triggers, or a referential action may reach one. */
int db_trigger_relevant(db_stmt_t *s)
{
    trigger_run_t *r;
    if (!s->triggers) return 0;
    for (r = s->triggers->runs; r; r = r->next)
        if (r->subject == s->table && fires_now(s->triggers, r->entry)) return 1;
    return db_references_involved(s->db, s->table);
}

int db_triggers_possible(db_stmt_t *s)
{
    return s->db->has_triggers && s->table && !s->table->info &&
           (s->kind == ST_INSERT || s->kind == ST_UPDATE || s->kind == ST_DELETE || s->kind == ST_MERGE);
}

static int set_current(const db_t *db, const struct db_trigger_set *set)
{
    return set->ddl == db->ddl_serial && set->resolution == db->resolution_serial && set->auth == db->auth_serial &&
           set->rls == db->rls_serial && set->language == db->settings[DB_SETTING_LANGUAGE];
}

/* A statement's triggers: the session's kept set when nothing they were
 * prepared under changed and no statement uses it; else a new one. */
db_status_t db_trigger_begin(db_stmt_t *s)
{
    struct db_trigger_set **kept, *set;
    db_status_t status;
    kept = db_session_triggers(s->db);
    if (kept && *kept && !(*kept)->busy) {
        if (set_current(s->db, *kept)) {
            (*kept)->busy = 1;
            (*kept)->replica = db_replica_role(s->db);
            s->triggers = *kept;
            return DB_OK;
        }
        db_trigger_set_free(s->db, *kept);
        *kept = NULL;
    }
    status = collect(s->db, &set);
    s->triggers = set;
    if (status != DB_OK || !set) return status;
    set->ddl = s->db->ddl_serial;
    set->resolution = s->db->resolution_serial;
    set->auth = s->db->auth_serial;
    set->rls = s->db->rls_serial;
    set->language = s->db->settings[DB_SETTING_LANGUAGE];
    set->busy = 1;
    set->replica = db_replica_role(s->db);
    return DB_OK;
}

/* The statement is done with its triggers: kept for the session's next
 * as they were before it, when the catalog is as they were prepared for.
 * A failed statement keeps no set it made and undoes what it loaded and
 * prepared in the kept one, so that it leaves the memory as it was. */
void db_trigger_finish(db_stmt_t *s, db_status_t status)
{
    struct db_trigger_set **kept, *set;
    trigger_run_t *r;
    db_table_t *t;
    size_t i, j, width;
    int side;
    set = s->triggers;
    s->triggers = NULL;
    if (!set) return;
    kept = db_session_triggers(s->db);
    /* A statement inside another's triggers keeps none: the outer one's,
     * prepared further, is the one to keep. */
    if (!kept || (*kept && *kept != set) || !set_current(s->db, set) ||
        (*kept != set && (status != DB_OK || s->db->trigger_depth))) {
        if (kept && *kept == set) *kept = NULL;
        db_trigger_set_free(s->db, set);
        return;
    }
    for (r = set->runs; r; r = r->next) {
        if (status != DB_OK && (r->fresh & 1)) unload(s->db, r);
        else if (status != DB_OK && (r->fresh & 2)) unprepare(s->db, r);
        r->fresh = r->skipped = 0;
        if (r->when) {
            db_reset(r->when);
            db_clear_bindings(r->when);
        }
        for (i = 0; r->def && i < r->def->step_count; i++)
            if (r->steps[i].stmt) {
                db_reset(r->steps[i].stmt);
                db_clear_bindings(r->steps[i].stmt);
            }
        db_trigger_routine_reset(s->db, r->routine);
        /* The transition tables' rows, and their room. */
        for (side = 0; side < 2; side++) {
            t = r->transition[side];
            if (!t) continue;
            width = ds_vec_size(&t->columns);
            for (j = 0; j < ds_vec_size(&t->rows); j++) db_row_destroy(s->db, db_slot(t, j)->stored, width);
            ds_vec_destroy(&t->rows);
            ds_vec_init(&t->rows, sizeof(db_row_slot_t), &s->db->context);
            t->last_id = 0;
        }
    }
    set->busy = 0;
    *kept = set;
}

/* CREATE TRIGGER compiles every part once, with empty transition tables. */
db_status_t db_trigger_validate(db_t *db, const char *text, db_table_t *subject)
{
    trigger_run_t *r;
    db_status_t status;
    size_t i;
    r = (trigger_run_t *)db_calloc(db, 1, sizeof(*r));
    if (!r) return db_alloc_error(db);
    r->name = "";
    r->subject = subject;
    r->entry = NULL;
    r->text = db_copy(db, text, strlen(text));
    r->def = (db_trigger_def_t *)db_calloc(db, 1, sizeof(*r->def));
    if (!r->text || !r->def) { run_free(db, r); return db_alloc_error(db); }
    status = db_trigger_parse(db, r->text, r->def);
    if (status == DB_OK && r->def->instead != (subject->view_text != NULL))
        status = db_fail(db, DB_TYPE, 0, r->def->instead ? "an INSTEAD OF trigger's table must be a view" :
                         "a trigger's table must be a base table");
    for (i = 0; status == DB_OK && i < r->def->column_count; i++)
        if (column_index(subject, r->def->columns[i]) < 0)
            status = db_fail(db, DB_NOT_FOUND, 0, "unknown UPDATE OF column");
    if (status == DB_OK) status = prepare_run(db, r);
    run_free(db, r);
    return status;
}
