/* Sessions: what a connection keeps between its statements (SET's values,
 * the time zone, the access mode, the schema, the user and role, PREPARE's
 * names and the cursors), so one database serves several connections in
 * turn, as dsadb --serve does. The handle's own state is a session too:
 * the one db_session_use(db, NULL) returns to. Temporary tables stay the
 * database's. */
#include "internal.h"

#include <string.h>

struct db_session {
    long settings[DB_SETTING_COUNT];
    int session_read_only, session_zone, next_access_mode, text_mode, foreign_checks_off;
    char *session_user, *session_role, *session_schema;
    ds_vec_t prepared, cursors;
};

/* A session as a new connection's: the settings' defaults, no SETs. */
static void blank(db_t *db, db_session_t *s)
{
    int i;
    memset(s, 0, sizeof(*s));
    for (i = 0; i < DB_SETTING_COUNT; i++) s->settings[i] = db_setting_default(i);
    ds_vec_init(&s->prepared, sizeof(db_prepared_t), &db->context);
    ds_vec_init(&s->cursors, sizeof(db_cursor_t *), &db->context);
}

db_status_t db_session_new(db_t *db, db_session_t **out)
{
    db_session_t *s;
    if (!db || !out) return DB_ERROR;
    db_clear_error(db);
    s = (db_session_t *)db_alloc(db, sizeof(*s));
    if (!s) return db_alloc_error(db);
    blank(db, s);
    *out = s;
    return DB_OK;
}

/* The handle's state moves into s (which held none). */
static void save(db_t *db, db_session_t *s)
{
    memcpy(s->settings, db->settings, sizeof(s->settings));
    s->session_read_only = db->session_read_only;
    s->session_zone = db->session_zone;
    s->next_access_mode = db->next_access_mode;
    s->text_mode = db->text_mode;
    s->foreign_checks_off = db->foreign_checks_off;
    s->session_user = db->session_user;
    s->session_role = db->session_role;
    s->session_schema = db->session_schema;
    s->prepared = db->prepared;
    s->cursors = db->cursors;
}

/* s's state moves into the handle; s then holds none. */
static void load(db_t *db, db_session_t *s)
{
    memcpy(db->settings, s->settings, sizeof(db->settings));
    db->session_read_only = s->session_read_only;
    db->session_zone = s->session_zone;
    db->next_access_mode = s->next_access_mode;
    db->text_mode = s->text_mode;
    db->foreign_checks_off = s->foreign_checks_off;
    db->session_user = s->session_user;
    db->session_role = s->session_role;
    db->session_schema = s->session_schema;
    db->prepared = s->prepared;
    db->cursors = s->cursors;
    s->session_user = s->session_role = s->session_schema = NULL;
    ds_vec_init(&s->prepared, sizeof(db_prepared_t), &db->context);
    ds_vec_init(&s->cursors, sizeof(db_cursor_t *), &db->context);
}

static int same_text(const char *a, const char *b)
{
    return a == b || (a && b && !strcmp(a, b));
}

/* Makes session (NULL: the handle's own) the one statements run in. Not
 * inside a transaction: its changes belong to the session that began it. */
db_status_t db_session_use(db_t *db, db_session_t *session)
{
    db_session_t *from, *to;
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (session == db->current_session) return DB_OK;
    if (db->transaction) return db_fail(db, DB_STATE, 0, "a session changes only between transactions");
    if (!db->home_session) {
        db->home_session = (db_session_t *)db_alloc(db, sizeof(*db->home_session));
        if (!db->home_session) return db_alloc_error(db);
        blank(db, db->home_session);
    }
    from = db->current_session ? db->current_session : db->home_session;
    to = session ? session : db->home_session;
    ds_vec_destroy(&from->prepared);
    ds_vec_destroy(&from->cursors);
    save(db, from);
    load(db, to);
    db->current_session = session;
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
    while (ds_vec_size(&s->prepared)) {
        db_prepared_t entry;
        ds_vec_pop(&s->prepared, &entry);
        db_free(db, entry.name);
        db_free(db, entry.text);
    }
    ds_vec_destroy(&s->prepared);
    keep = db->cursors;
    db->cursors = s->cursors;
    db_destroy_cursors(db);
    db->cursors = keep;
    db_free(db, s->session_user);
    db_free(db, s->session_role);
    db_free(db, s->session_schema);
    db_free(db, s);
}

/* Frees a session the handle is not using. */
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
    }
    if (db->home_session) {
        release(db, db->home_session);
        db->home_session = NULL;
    }
}
