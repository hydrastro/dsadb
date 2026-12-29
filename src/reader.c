/* Engine threads' copies (the server's --engine-threads, server.c).
 *
 * A server can answer reads on more than one core: each engine thread
 * owns a database of its own, opened from a snapshot of the primary and
 * kept current by the primary's change records, as a hot standby is.
 * Nothing in the engine is shared between threads; what moves between
 * them is records, statements and the reply's bytes.
 *
 * A copy answers what the primary would: it runs a statement only once
 * it has applied every commit the primary acknowledged before the
 * statement came, under the client's session state (settings, time
 * zone, user, role, schema, pid) carried over with it. What it cannot
 * answer as the primary would it refuses, and the server runs that
 * statement on the primary instead: anything but a SELECT, a locking
 * read, sequences, set_config, advisory locks, and the views and
 * functions of the server's own state (activity, locks, statistics,
 * sizes, log positions, recovery). A write it runs only to capture: in a
 * transaction it never commits, what the write changed going to the
 * primary as a write set (writeset.c), which applies it or runs the
 * statement itself. */
#include "internal.h"

#include <stdio.h>
#include <string.h>

db_status_t db_reader_copy_begin(db_t *db, unsigned long serial)
{
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (db->live || db->read_store || db->writer)
        return db_fail(db, DB_STATE, 0, "an engine thread's copy is an in-memory database");
    if (db->transaction || db->parked) return db_fail(db, DB_STATE, 0, "a transaction is open");
    db->stream_serial = serial;
    db->reader_copy = DB_COPY_READS;
    return DB_OK;
}

int db_is_reader_copy(const db_t *db)
{
    return db && db->reader_copy;
}

/* ---- writes on a copy ---------------------------------------------------- */

/* A write statement on the copy (the engine threads' writes, writeset.c):
 * it runs in a transaction the copy never commits, its changes captured as
 * a write set for the primary, then undone. The transaction's access mode
 * is the session's, as BEGIN's would be. */
db_status_t db_reader_write_begin(db_t *db)
{
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (!db->reader_copy) return db_fail(db, DB_STATE, 0, "only an engine thread's copy captures writes");
    if (db->transaction || db->parked) return db_fail(db, DB_STATE, 0, "a transaction is open");
    db->reader_copy |= DB_COPY_WRITES;
    db->transaction = 1;
    db->txn_stamp = ++db->transaction_serial;
    db_constraint_modes_end(db);
    db->pinned = db->doomed = 0;
    db->read_only = db->next_access_mode ? db->next_access_mode == 1 : db->session_read_only;
    return DB_OK;
}

db_status_t db_reader_write_capture(db_t *db, unsigned char **out, size_t *size)
{
    if (!db || !out || !size) return DB_ERROR;
    *out = NULL;
    *size = 0;
    if (!(db->reader_copy & DB_COPY_WRITES)) return db_fail(db, DB_STATE, 0, "no write is being captured");
    return db_writeset_capture(db, out, size);
}

void db_reader_write_end(db_t *db)
{
    if (!db || !(db->reader_copy & DB_COPY_WRITES)) return;
    db_writeset_draws_end(db);
    db_undo_to(db, 0);
    ds_vec_clear(&db->savepoints);
    db_marks_truncate(db, 0);
    db->transaction = 0;
    db->read_only = 0;
    db_settings_end(db, 0);
    db->reader_copy &= ~DB_COPY_WRITES;
}

unsigned long db_schema_serial(const db_t *db)
{
    return db ? db->ddl_serial : 0;
}

db_status_t db_reader_refuses(db_t *db, const char *what)
{
    char message[160];
    if (!db->reader_copy || db->applying) return DB_OK;
    sprintf(message, "%.120s is answered by the primary", what);
    return db_fail_state(db, "55000", DB_STATE, 0, message);
}

/* The views of the server's own state, which a copy does not have. */
int db_reader_refuses_view(int info)
{
    switch (info) {
    case INFO_PG_CURSORS: case INFO_PG_SETTINGS: case INFO_PG_STAT_TABLES: case INFO_PG_LOCKS:
    case INFO_PG_STAT_ACTIVITY: case INFO_PG_STAT_ARCHIVER: case INFO_PG_STAT_REPLICATION:
    case INFO_PG_STAT_WAL_RECEIVER: case INFO_PG_STAT_STATEMENTS: case INFO_PG_STATS:
    case INFO_PG_STAT_DATABASE: case INFO_PG_STAT_DATABASE_CONFLICTS: case INFO_PG_STAT_BGWRITER:
    case INFO_PG_STAT_WAL: case INFO_PG_STAT_INDEXES: case INFO_PG_STATIO_TABLES: case INFO_PG_STATIO_INDEXES:
    case INFO_PG_REPLICATION_SLOTS: case INFO_PG_PREPARED_XACTS: case INFO_PG_STAT_USER_FUNCTIONS:
    case INFO_PG_STAT_SYS_TABLES: case INFO_PG_LS_WALDIR: case INFO_PG_PREPARED_STATEMENTS:
    case INFO_PG_SUBSCRIPTION: case INFO_DSADB_BUFFER_POOL: case INFO_DSADB_STORAGE: case INFO_DSADB_ENGINES:
    case INFO_DSADB_INDEX_ADVICE: case INFO_DSADB_STORE:
        return 1;
    default:
        return 0;
    }
}

/* pg_catalog's functions of the server's own state or with effects. */
int db_reader_refuses_function(int code)
{
    switch (code) {
    case PGF_STAT_STATEMENTS_RESET: case PGF_CANCEL_BACKEND: case PGF_TERMINATE_BACKEND: case PGF_IS_IN_RECOVERY:
    case PGF_CURRENT_WAL_LSN: case PGF_LAST_WAL_REPLAY_LSN: case PGF_LAST_XACT_REPLAY_TIMESTAMP:
    case PGF_SWITCH_WAL: case PGF_PROMOTE: case PGF_REPLAY_PAUSE: case PGF_REPLAY_RESUME: case PGF_REPLAY_PAUSED:
    case PGF_REPLAY_PAUSE_STATE: case PGF_RELOAD_CONF: case PGF_DATABASE_SIZE: case PGF_START_TIME:
    case PGF_TXID_CURRENT: case PGF_TXID_IF_ASSIGNED: case PGF_STAT_RESET: case PGF_STAT_RESET_SHARED:
    case PGF_STAT_RESET_TABLE: case PGF_RELATION_SIZE: case PGF_INDEXES_SIZE: case PGF_TABLE_SIZE:
    case PGF_TOTAL_SIZE:
        return 1;
    default:
        return 0;
    }
}

/* ---- a session's state, from one database to another ---------------------- */

#define STATE_NAME 64

typedef struct state {
    unsigned long magic;
    long settings[DB_SETTING_COUNT];
    int session_read_only, session_zone, next_access_mode, next_isolation, text_mode, foreign_checks_off;
    long pid;
    /* Names, each with whether there is one: the zone's (SET TIME ZONE
     * 'Europe/Rome'), the session's user, role and schema, the login. */
    char zone[STATE_NAME], user[STATE_NAME], role[STATE_NAME], schema[STATE_NAME], login[STATE_NAME];
    unsigned char has_zone, has_user, has_role, has_schema, has_login;
} state_t;

#define STATE_MAGIC 0x52535431UL    /* "RST1" */

static int put_name(char out[STATE_NAME], const char *name)
{
    if (!name) {
        out[0] = '\0';
        return 0;
    }
    if (strlen(name) >= STATE_NAME) return -1;
    strcpy(out, name);
    return 1;
}

db_status_t db_session_state_save(db_t *db, unsigned char *out, size_t capacity, size_t *size)
{
    state_t st;
    int zone, user, role, schema, login;
    if (!db || !out || !size) return DB_ERROR;
    *size = sizeof(st);
    if (capacity < sizeof(st)) return db_fail(db, DB_LIMIT, 0, "the session's state takes more room");
    memset(&st, 0, sizeof(st));
    st.magic = STATE_MAGIC;
    memcpy(st.settings, db->settings, sizeof(st.settings));
    st.session_read_only = db->session_read_only;
    st.session_zone = db->session_zone;
    st.next_access_mode = db->next_access_mode;
    st.next_isolation = db->next_isolation;
    st.text_mode = db->text_mode;
    st.foreign_checks_off = db->foreign_checks_off;
    st.pid = db_session_pid(db, db->current_session);
    zone = put_name(st.zone, db->session_named ? db_zone_name(db->session_named) : NULL);
    user = put_name(st.user, db->session_user);
    role = put_name(st.role, db->session_role);
    schema = put_name(st.schema, db->session_schema);
    login = put_name(st.login, db->login_user);
    if (zone < 0 || user < 0 || role < 0 || schema < 0 || login < 0)
        return db_fail(db, DB_LIMIT, 0, "a name of the session is too long");
    st.has_zone = (unsigned char)zone;
    st.has_user = (unsigned char)user;
    st.has_role = (unsigned char)role;
    st.has_schema = (unsigned char)schema;
    st.has_login = (unsigned char)login;
    memcpy(out, &st, sizeof(st));
    return DB_OK;
}

/* A name of the handle's set to the state's: 1 when it changed. */
static int take_name(db_t *db, char **slot, const char *name, int has, db_status_t *status)
{
    char *copy;
    if (!has) {
        if (!*slot) return 0;
        db_free(db, *slot);
        *slot = NULL;
        return 1;
    }
    if (*slot && !strcmp(*slot, name)) return 0;
    copy = db_copy(db, name, strlen(name));
    if (!copy) {
        *status = db_alloc_error(db);
        return 0;
    }
    db_free(db, *slot);
    *slot = copy;
    return 1;
}

db_status_t db_session_state_load(db_t *db, const unsigned char *in, size_t size)
{
    state_t st;
    db_status_t status;
    int i, auth, schema;
    if (!db || !in) return DB_ERROR;
    db_clear_error(db);
    if (size != sizeof(st)) return db_fail(db, DB_FORMAT, 0, "not a session's state of this build");
    memcpy(&st, in, sizeof(st));
    if (st.magic != STATE_MAGIC) return db_fail(db, DB_FORMAT, 0, "not a session's state of this build");
    if (db->transaction) return db_fail(db, DB_STATE, 0, "a transaction is open");
    status = DB_OK;
    for (i = 0; i < DB_SETTING_COUNT && status == DB_OK; i++)
        if (db->settings[i] != st.settings[i]) status = db_setting_assign(db, i, st.settings[i], 0);
    if (status != DB_OK) return status;
    db->session_read_only = st.session_read_only;
    db->next_access_mode = st.next_access_mode;
    db->next_isolation = st.next_isolation;
    db->text_mode = st.text_mode;
    db->foreign_checks_off = st.foreign_checks_off;
    if (st.has_zone) {
        if (!db->session_named || strcmp(db_zone_name(db->session_named), st.zone)) {
            status = db_set_time_zone(db, st.zone, 0);
            if (status != DB_OK) return status;
        }
    } else {
        db->session_named = NULL;
        db->session_zone = st.session_zone;
    }
    auth = take_name(db, &db->login_user, st.login, st.has_login, &status);
    auth |= take_name(db, &db->session_user, st.user, st.has_user, &status);
    auth |= take_name(db, &db->session_role, st.role, st.has_role, &status);
    schema = take_name(db, &db->session_schema, st.schema, st.has_schema, &status);
    if (status != DB_OK) return status;
    if (auth || schema) db->resolution_serial++;
    if (auth) db_auth_changed(db);
    if (db->current_session) (void)db_session_set_pid(db->current_session, st.pid);
    return DB_OK;
}

int db_session_made_temporaries(const db_t *db)
{
    return db && db->session_temporaries;
}

int db_session_serializable(const db_t *db)
{
    long level;
    if (!db) return 0;
    level = db->next_isolation ? db->next_isolation : db->settings[DB_SETTING_DEFAULT_ISOLATION];
    return level >= 3;
}
