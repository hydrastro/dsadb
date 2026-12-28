/* Sessions: what a connection keeps between its statements (SET's values,
 * the time zone, the access mode, the schema, the user and role, PREPARE's
 * names and the cursors) and its open transaction, so one database serves
 * several connections, as dsadb --serve does. The handle's own state is a
 * session too: the one db_session_use(db, NULL) returns to. Temporary
 * tables stay the database's. A transaction parks in its session while
 * another runs (concurrency.c). */
#include "internal.h"

#include <string.h>

struct db_session {
    long settings[DB_SETTING_COUNT];
    int session_read_only, session_zone, next_access_mode, next_isolation, text_mode, foreign_checks_off;
    const struct db_zone *session_named;
    char *session_user, *session_role, *session_schema, *login_user;
    ds_vec_t prepared, cursors, mdx_objects;
    int temporaries;                /* It made temporary objects (reader.c). */
    /* Its transaction, parked: its changes out of the tables. */
    int transaction, read_only, doomed;
    unsigned long txn_stamp;
    unsigned long temp_id;          /* Its temporary tables' namespace: pg_temp_<temp_id>. */
    long pid;                       /* Its pid in pg_stat_activity and pg_locks (the server's). */
    int snapshot_on;                /* Its transaction's snapshot (REPEATABLE READ). */
    int snapshot_pending;           /* Its first query takes it. */
    unsigned long snapshot;
    int isolation, txn_queried;     /* Its transaction's level, and whether a statement ran in it. */
    db_ssi_xact_t *ssi;             /* Its transaction's watch (SERIALIZABLE, ssi.c). */
    ds_vec_t journal, savepoints, marks;
    ds_vec_t constraint_modes;      /* Its transaction's SET CONSTRAINTS (reference.c). */
    unsigned long parked_serial;    /* The commits counted when it parked. */
    struct db_settings_saved *settings_saved; /* Its transaction's SETs (settings.c). */
    int settings_changed;
    db_temporal_t version_time;
    int version_time_set;
    /* PostgreSQL's custom settings (app.user): db_custom_t, by name. They
     * stay here while the session runs too (custom, below). */
    ds_vec_t custom;
    int custom_ready;
    int trigger_bodies;             /* Trigger bodies running: pg_trigger_depth(). */
    struct db_trigger_set *triggers; /* Its statements' triggers, kept prepared (trigger.c). */
};

/* A custom setting: its value, and while a transaction changed it, the
 * value before it and the one a commit keeps (SET LOCAL's is neither). */
typedef struct db_custom {
    char *name, *value, *before, *after;
    int changed;
} db_custom_t;

/* A session as a new connection's: the settings' defaults, no SETs. */
static void blank(db_t *db, db_session_t *s)
{
    int i;
    memset(s, 0, sizeof(*s));
    for (i = 0; i < DB_SETTING_COUNT; i++) s->settings[i] = db_setting_default(i);
    ds_vec_init(&s->prepared, sizeof(db_prepared_t), &db->context);
    ds_vec_init(&s->cursors, sizeof(db_cursor_t *), &db->context);
    ds_vec_init(&s->mdx_objects, sizeof(db_mdx_object_t), &db->context);
    ds_vec_init(&s->journal, sizeof(db_change_t), &db->context);
    ds_vec_init(&s->savepoints, sizeof(db_savepoint_t), &db->context);
    ds_vec_init(&s->marks, sizeof(row_mark_t), &db->context);
    ds_vec_init(&s->constraint_modes, sizeof(db_constraint_mode_t), &db->context);
}

/* A new session starts with the settings of the handle's own session (a
 * server's --set values, as postgresql.conf gives its connections), not
 * with what another session SET. */
void db_session_text_mode(db_session_t *s, int flag, int on)
{
    if (!s) return;
    if (on) s->text_mode |= flag;
    else s->text_mode &= ~flag;
}

db_status_t db_session_new(db_t *db, db_session_t **out)
{
    db_session_t *s;
    if (!db || !out) return DB_ERROR;
    db_clear_error(db);
    if (db->writer) {
        *out = NULL;
        return db_fail(db, DB_STATE, 0, "paged writers use a single exclusive session");
    }
    s = (db_session_t *)db_alloc(db, sizeof(*s));
    if (!s) return db_alloc_error(db);
    blank(db, s);
    memcpy(s->settings, db->current_session && db->home_session ? db->home_session->settings : db->settings,
           sizeof(s->settings));
    s->temp_id = ++db->session_serial;
    s->pid = (long)s->temp_id;
    *out = s;
    return DB_OK;
}

/* A setting of the database as a whole: the handle's own session's. */
long db_setting_global(const db_t *db, int which)
{
    return db->current_session && db->home_session ? db->home_session->settings[which] : db->settings[which];
}

/* The handle's state moves into s (which held none). */
static void save(db_t *db, db_session_t *s)
{
    memcpy(s->settings, db->settings, sizeof(s->settings));
    s->session_read_only = db->session_read_only;
    s->session_zone = db->session_zone;
    s->session_named = db->session_named;
    s->next_access_mode = db->next_access_mode;
    s->next_isolation = db->next_isolation;
    s->text_mode = db->text_mode;
    s->foreign_checks_off = db->foreign_checks_off;
    s->session_user = db->session_user;
    s->session_role = db->session_role;
    s->session_schema = db->session_schema;
    s->login_user = db->login_user;
    s->prepared = db->prepared;
    s->cursors = db->cursors;
    s->mdx_objects = db->mdx_objects;
    s->temporaries = db->session_temporaries;
}

/* s's state moves into the handle; s then holds none. */
static void load(db_t *db, db_session_t *s)
{
    memcpy(db->settings, s->settings, sizeof(db->settings));
    db->session_read_only = s->session_read_only;
    db->session_zone = s->session_zone;
    db->session_named = s->session_named;
    db->next_access_mode = s->next_access_mode;
    db->next_isolation = s->next_isolation;
    db->text_mode = s->text_mode;
    db->foreign_checks_off = s->foreign_checks_off;
    db->session_user = s->session_user;
    db->session_role = s->session_role;
    db->session_schema = s->session_schema;
    db->login_user = s->login_user;
    db->prepared = s->prepared;
    db->cursors = s->cursors;
    db->mdx_objects = s->mdx_objects;
    db->session_temporaries = s->temporaries;
    s->session_user = s->session_role = s->session_schema = s->login_user = NULL;
    ds_vec_init(&s->prepared, sizeof(db_prepared_t), &db->context);
    ds_vec_init(&s->cursors, sizeof(db_cursor_t *), &db->context);
    ds_vec_init(&s->mdx_objects, sizeof(db_mdx_object_t), &db->context);
}

/* The open transaction (parked) moves into s; the handle has none. */
static void save_transaction(db_t *db, db_session_t *s)
{
    s->transaction = db->transaction;
    s->read_only = db->read_only;
    s->doomed = db->doomed;
    s->txn_stamp = db->txn_stamp;
    s->snapshot_on = db->snapshot_on;
    s->snapshot_pending = db->snapshot_pending;
    s->snapshot = db->snapshot;
    s->isolation = db->isolation;
    s->txn_queried = db->txn_queried;
    s->ssi = db->ssi;
    db->snapshot_on = 0;
    db->snapshot_pending = 0;
    db->snapshot = 0;
    db->isolation = db->txn_queried = 0;
    db->ssi = NULL;
    ds_vec_destroy(&s->journal);
    ds_vec_destroy(&s->savepoints);
    ds_vec_destroy(&s->marks);
    ds_vec_destroy(&s->constraint_modes);
    s->journal = db->journal;
    s->savepoints = db->savepoints;
    s->marks = db->marks;
    s->constraint_modes = db->constraint_modes;
    s->parked_serial = db->commit_serial;
    ds_vec_init(&db->journal, sizeof(db_change_t), &db->context);
    ds_vec_init(&db->savepoints, sizeof(db_savepoint_t), &db->context);
    ds_vec_init(&db->marks, sizeof(row_mark_t), &db->context);
    ds_vec_init(&db->constraint_modes, sizeof(db_constraint_mode_t), &db->context);
    s->settings_changed = db->settings_changed;
    if (db->settings_changed) {
        db_settings_saved_t *swap;
        swap = s->settings_saved;
        s->settings_saved = db->settings_saved;
        db->settings_saved = swap;
    }
    s->version_time = db->version_time;
    s->version_time_set = db->version_time_set;
    db->transaction = db->read_only = db->doomed = db->pinned = 0;
    db->settings_changed = 0;
    db->version_time_set = 0;
}

static void load_transaction(db_t *db, db_session_t *s)
{
    db->transaction = s->transaction;
    db->read_only = s->read_only;
    db->doomed = s->doomed;
    db->txn_stamp = s->txn_stamp;
    db->snapshot_on = s->snapshot_on;
    db->snapshot_pending = s->snapshot_pending;
    db->snapshot = s->snapshot;
    db->isolation = s->isolation;
    db->txn_queried = s->txn_queried;
    db->ssi = s->ssi;
    s->isolation = s->txn_queried = 0;
    s->ssi = NULL;
    db->pinned = 0;
    ds_vec_destroy(&db->journal);
    ds_vec_destroy(&db->savepoints);
    ds_vec_destroy(&db->marks);
    ds_vec_destroy(&db->constraint_modes);
    db->journal = s->journal;
    db->savepoints = s->savepoints;
    db->marks = s->marks;
    db->constraint_modes = s->constraint_modes;
    ds_vec_init(&s->journal, sizeof(db_change_t), &db->context);
    ds_vec_init(&s->savepoints, sizeof(db_savepoint_t), &db->context);
    ds_vec_init(&s->marks, sizeof(row_mark_t), &db->context);
    ds_vec_init(&s->constraint_modes, sizeof(db_constraint_mode_t), &db->context);
    db->settings_changed = s->settings_changed;
    if (s->settings_changed) {
        db_settings_saved_t *swap;
        swap = db->settings_saved;
        db->settings_saved = s->settings_saved;
        s->settings_saved = swap;
    }
    db->version_time = s->version_time;
    db->version_time_set = s->version_time_set;
    s->transaction = s->read_only = s->doomed = 0;
    s->settings_changed = 0;
    s->version_time_set = 0;
}

static int same_text(const char *a, const char *b)
{
    return a == b || (a && b && !strcmp(a, b));
}

/* Makes session (NULL: the handle's own) the one statements run in. An
 * open transaction parks in the session that leaves, unless it cannot
 * (DB_BUSY); the arriving session's parked transaction returns. */
db_status_t db_session_use(db_t *db, db_session_t *session)
{
    db_session_t *from, *to;
    db_status_t status;
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (session == db->current_session) return DB_OK;
    /* An autocommit read's watch ends with its statement (ssi.c). */
    db_ssi_settle(db);
    if (db->transaction && !db_txn_parkable(db))
        return db_fail_state(db, "55P03", DB_BUSY, 0, "another session's transaction holds the database until it ends");
    if (!db->home_session) {
        db->home_session = (db_session_t *)db_alloc(db, sizeof(*db->home_session));
        if (!db->home_session) return db_alloc_error(db);
        blank(db, db->home_session);
    }
    from = db->current_session ? db->current_session : db->home_session;
    to = session ? session : db->home_session;
    if (db->transaction) {
        status = db_txn_park(db, from);
        if (status != DB_OK) return status;
    }
    /* The leaving transaction's snapshot view goes with it. */
    db_snapshot_leave(db);
    ds_vec_destroy(&from->prepared);
    ds_vec_destroy(&from->cursors);
    save(db, from);
    save_transaction(db, from);
    load(db, to);
    load_transaction(db, to);
    db->current_session = session;
    db->temp_id = session ? session->temp_id : 0;
    /* A snapshot's view before its changes return. */
    db_snapshot_enter(db);
    if (db->transaction) (void)db_txn_unpark(db, to, to->parked_serial != db->commit_serial);
    /* Statements resolve names and privileges again under another schema
     * or user; PREPARE's names are another set. */
    if (!same_text(from->session_schema, db->session_schema) || !same_text(from->session_user, db->session_user) ||
        !same_text(from->session_role, db->session_role))
        db->resolution_serial++;
    if (!same_text(from->session_user, db->session_user) || !same_text(from->session_role, db->session_role))
        db_auth_changed(db);
    db->prepared_serial++;
    return DB_OK;
}

static void release(db_t *db, db_session_t *s)
{
    ds_vec_t keep;
    db_trigger_set_free(db, s->triggers);
    s->triggers = NULL;
    if (s->transaction) db_txn_forget(db, s, &s->journal);
    db_marks_forget(db, s, &s->marks);
    db_advisory_forget(db, s);
    db_notify_forget(db, s);
    if (s->snapshot_on) db_snapshot_forget(db, s);
    if (s->ssi) db_ssi_abort(db, s->ssi);
    s->ssi = NULL;
    ds_vec_destroy(&s->journal);
    ds_vec_destroy(&s->savepoints);
    ds_vec_destroy(&s->marks);
    ds_vec_destroy(&s->constraint_modes);
    while (ds_vec_size(&s->prepared)) {
        db_prepared_t entry;
        ds_vec_pop(&s->prepared, &entry);
        db_free(db, entry.name);
        db_free(db, entry.text);
    }
    ds_vec_destroy(&s->prepared);
    db_mdx_objects_free(db, &s->mdx_objects);
    keep = db->cursors;
    db->cursors = s->cursors;
    db_destroy_cursors(db);
    db->cursors = keep;
    db_drop_temporary(db, s->temp_id);
    db_free(db, s->session_user);
    db_free(db, s->session_role);
    db_free(db, s->session_schema);
    db_free(db, s->login_user);
    db_free(db, s->settings_saved);
    if (s->custom_ready) {
        size_t i;
        for (i = 0; i < ds_vec_size(&s->custom); i++) {
            db_custom_t *c;
            c = (db_custom_t *)ds_vec_at(&s->custom, i);
            db_free(db, c->name);
            db_free(db, c->value);
            db_free(db, c->before);
            db_free(db, c->after);
        }
        ds_vec_destroy(&s->custom);
    }
    db_free(db, s);
}

/* ---- custom settings ------------------------------------------------------ */

/* The session statements run in: the current one, or the handle's own,
 * whose record is made when first needed; NULL when memory runs out. */
static db_session_t *running(db_t *db)
{
    db_session_t *s;
    if (!db->current_session && !db->home_session) {
        db->home_session = (db_session_t *)db_alloc(db, sizeof(*db->home_session));
        if (!db->home_session) return NULL;
        blank(db, db->home_session);
    }
    s = db->current_session ? db->current_session : db->home_session;
    if (!s->custom_ready) {
        ds_vec_init(&s->custom, sizeof(db_custom_t), &db->context);
        s->custom_ready = 1;
    }
    return s;
}

/* The session's kept triggers; NULL when its record cannot be made. */
struct db_trigger_set **db_session_triggers(db_t *db)
{
    db_session_t *s;
    s = running(db);
    return s ? &s->triggers : NULL;
}

/* At close, before statements are counted: the handle's own session's
 * and the current one's. */
void db_session_triggers_free(db_t *db)
{
    db_session_t *s;
    int i;
    for (i = 0; i < 2; i++) {
        s = i ? db->current_session : db->home_session;
        if (!s) continue;
        db_trigger_set_free(db, s->triggers);
        s->triggers = NULL;
    }
}

/* A trigger's body starts (1) or ends (-1); a session that could not be
 * made counts nothing. */
void db_trigger_depth_add(db_t *db, int delta)
{
    db_session_t *s;
    s = delta > 0 ? running(db) : db->current_session ? db->current_session : db->home_session;
    if (s && (delta > 0 || s->trigger_bodies > 0)) s->trigger_bodies += delta;
}

int db_trigger_depth(db_t *db)
{
    db_session_t *s;
    s = db->current_session ? db->current_session : db->home_session;
    return s ? s->trigger_bodies : 0;
}

static db_custom_t *custom_find(db_session_t *s, const char *name, size_t n)
{
    size_t i, k;
    db_custom_t *c;
    for (i = 0; i < ds_vec_size(&s->custom); i++) {
        c = (db_custom_t *)ds_vec_at(&s->custom, i);
        for (k = 0; k < n && c->name[k] &&
                    (c->name[k] == (name[k] >= 'A' && name[k] <= 'Z' ? name[k] + 'a' - 'A' : name[k])); k++) {}
        if (k == n && !c->name[k]) return c;
    }
    return NULL;
}

static char *custom_copy(db_t *db, const char *text, size_t n, int lower)
{
    char *copy;
    size_t i;
    copy = (char *)db_alloc(db, n + 1);
    if (!copy) return NULL;
    for (i = 0; i < n; i++) copy[i] = (char)(lower && text[i] >= 'A' && text[i] <= 'Z' ? text[i] + 'a' - 'A' : text[i]);
    copy[n] = '\0';
    return copy;
}

/* A custom setting's value, NULL when the session has none. */
const char *db_custom_get(db_t *db, const char *name, size_t n)
{
    db_session_t *s;
    db_custom_t *c;
    s = db->current_session ? db->current_session : db->home_session;
    if (!s || !s->custom_ready) return NULL;
    c = custom_find(s, name, n);
    return c ? c->value : NULL;
}

/* SET [LOCAL] name = value, set_config and RESET (value NULL: empty, as
 * PostgreSQL resets a custom setting). In a transaction a ROLLBACK undoes
 * it; LOCAL lasts until the transaction ends, and does nothing outside
 * one. */
db_status_t db_custom_set(db_t *db, const char *name, size_t n, const char *value, size_t size, int local)
{
    db_session_t *s;
    db_custom_t *c, made;
    char *copy;
    if (local && !db->transaction) return DB_OK;
    s = running(db);
    if (!s) return db_alloc_error(db);
    c = custom_find(s, name, n);
    if (!c) {
        memset(&made, 0, sizeof(made));
        made.name = custom_copy(db, name, n, 1);
        made.value = custom_copy(db, "", 0, 0);
        if (!made.name || !made.value || ds_vec_push(&s->custom, &made) != DS_OK) {
            db_free(db, made.name);
            db_free(db, made.value);
            return db_alloc_error(db);
        }
        c = (db_custom_t *)ds_vec_at(&s->custom, ds_vec_size(&s->custom) - 1);
        if (db->transaction) {
            /* Made in the transaction: a ROLLBACK leaves it empty. */
            c->changed = 1;
            c->before = custom_copy(db, "", 0, 0);
            c->after = custom_copy(db, "", 0, 0);
            if (!c->before || !c->after) return db_alloc_error(db);
        }
    }
    copy = custom_copy(db, value ? value : "", value ? size : 0, 0);
    if (!copy) return db_alloc_error(db);
    if (db->transaction && !c->changed) {
        c->changed = 1;
        c->before = custom_copy(db, c->value, strlen(c->value), 0);
        c->after = custom_copy(db, c->value, strlen(c->value), 0);
        if (!c->before || !c->after) {
            db_free(db, copy);
            return db_alloc_error(db);
        }
    }
    if (db->transaction && !local) {
        db_free(db, c->after);
        c->after = custom_copy(db, copy, strlen(copy), 0);
        if (!c->after) {
            db_free(db, copy);
            return db_alloc_error(db);
        }
    }
    db_free(db, c->value);
    c->value = copy;
    return DB_OK;
}

/* RESET ALL: every custom setting empty. */
db_status_t db_custom_reset_all(db_t *db)
{
    db_session_t *s;
    size_t i;
    db_status_t status;
    s = db->current_session ? db->current_session : db->home_session;
    if (!s || !s->custom_ready) return DB_OK;
    for (i = 0; i < ds_vec_size(&s->custom); i++) {
        db_custom_t *c;
        c = (db_custom_t *)ds_vec_at(&s->custom, i);
        status = db_custom_set(db, c->name, strlen(c->name), NULL, 0, 0);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* The transaction ended: a commit keeps SET's values, a rollback the
 * ones before; SET LOCAL's are gone either way. */
void db_custom_end(db_t *db, int committed)
{
    db_session_t *s;
    size_t i;
    s = db->current_session ? db->current_session : db->home_session;
    if (!s || !s->custom_ready) return;
    for (i = 0; i < ds_vec_size(&s->custom); i++) {
        db_custom_t *c;
        c = (db_custom_t *)ds_vec_at(&s->custom, i);
        if (!c->changed) continue;
        db_free(db, c->value);
        c->value = committed ? c->after : c->before;
        db_free(db, committed ? c->before : c->after);
        c->before = c->after = NULL;
        c->changed = 0;
        if (!c->value) c->value = custom_copy(db, "", 0, 0);
    }
}

/* A parked transaction's journal (concurrency.c), NULL when it has none. */
ds_vec_t *db_session_journal(db_session_t *s)
{
    return s && s->transaction ? &s->journal : NULL;
}

/* A parked transaction doomed (DB_DOOM_*): its changes dropped, its locks
 * released; its next statement fails with 40001, until ROLLBACK. */
void db_session_doom(db_t *db, db_session_t *s, int reason)
{
    if (!db || !s || !s->transaction || s->doomed || s == db->current_session ||
        (!db->current_session && s == db->home_session))
        return;
    db_txn_doom_parked(db, s, &s->journal, &s->savepoints);
    db_marks_forget(db, s, &s->marks);
    s->doomed = reason;
    /* It can only roll back: no one depends on what it read or wrote. */
    if (s->ssi) db_ssi_abort(db, s->ssi);
    s->ssi = NULL;
}

/* An older transaction's wound (deadlock_policy wound_wait), for the
 * server: session's parked transaction is doomed. */
db_status_t db_session_wound(db_t *db, db_session_t *session)
{
    if (!db || !session) return DB_ERROR;
    db_session_doom(db, session, DB_DOOM_WOUNDED);
    return DB_OK;
}

/* A transaction's age: the larger, the younger; 0 without one. The
 * session NULL: the one running. */
unsigned long db_transaction_stamp(db_t *db, const db_session_t *session)
{
    if (!db) return 0;
    if (!session || session == db->current_session) return db->transaction ? db->txn_stamp : 0;
    return session->transaction ? session->txn_stamp : 0;
}

int db_session_pinned(db_t *db)
{
    return db && db->transaction && !db_txn_parkable(db);
}

int db_session_in_transaction(const db_session_t *session)
{
    return session && session->transaction;
}

/* Frees a session the handle is not using; its parked transaction rolls
 * back. */
db_status_t db_session_free(db_t *db, db_session_t *session)
{
    if (!db) return DB_ERROR;
    if (!session) return DB_OK;
    db_clear_error(db);
    if (session == db->current_session) return db_fail(db, DB_STATE, 0, "the session is in use");
    release(db, session);
    return DB_OK;
}

/* At close: the handle's own state back, the stored copy freed. Sessions
 * the caller did not free are its own to free before. */
void db_sessions_close(db_t *db)
{
    if (db->current_session) {
        db->transaction = 0;
        (void)db_session_use(db, NULL);
        /* The handle's own transaction, parked meanwhile, ends too. */
        db_undo_to(db, 0);
        ds_vec_clear(&db->savepoints);
        db->transaction = 0;
    }
    if (db->home_session) {
        release(db, db->home_session);
        db->home_session = NULL;
    }
    db_txn_close(db);
}

/* A session's pid, as pg_stat_activity, pg_locks and pg_backend_pid show
 * it: the server's for a connection's session; 0 for the handle's own. */
long db_session_pid(const db_t *db, const db_session_t *s)
{
    if (!s || (const void *)s == (const void *)db || s == db->home_session) return 0;
    return s->pid;
}

db_status_t db_session_set_pid(db_session_t *s, long pid)
{
    if (!s) return DB_ERROR;
    s->pid = pid;
    return DB_OK;
}
