/* SQL/CLI (ISO/IEC 9075-3) over the DSA DB C API: handles, bound
 * parameters and columns, conversions, diagnostics, transactions and the
 * catalog functions. Only db.h is used: the CLI is a client of the
 * engine like any other, and lives in its own library. */
#include "db.h"
#include "sqlcli.h"
#include "settings_defaults.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ENV_MAGIC 0x53514c45UL
#define DBC_MAGIC 0x53514c43UL
#define STMT_MAGIC 0x53514c53UL
#define MAX_DIAGS 8
#define SQL_DATA_AT_EXEC (-2)
#define SQL_ATTR_ODBC_VERSION 200

typedef struct diag {
    char sqlstate[6];
    SQLINTEGER native;
    char message[SQL_MAX_MESSAGE_LENGTH];
} diag_t;

/* What every handle carries: the latest function's diagnostics. */
typedef struct handle {
    unsigned long magic;
    diag_t diags[MAX_DIAGS];
    int count;                     /* Records of the latest call. */
    int next_error;                /* SQLError's position among them. */
    SQLRETURN returned;
} handle_t;

struct dbc;
struct stmt;

typedef struct env {
    handle_t h;
    struct dbc *connections;
    SQLINTEGER odbc_version;
} env_t;

typedef struct dbc {
    handle_t h;
    env_t *env;
    struct dbc *next;
    db_t *db;
    int autocommit;
    char server[256];
    struct stmt *statements;
} dbc_t;

typedef struct param {
    int bound;
    SQLSMALLINT c_type, sql_type;
    SQLPOINTER value;
    SQLINTEGER buffer_length;
    SQLINTEGER *indicator;
} param_t;

typedef struct binding {
    int bound;
    SQLSMALLINT c_type;
    SQLPOINTER target;
    SQLINTEGER length;
    SQLINTEGER *indicator;
} binding_t;

typedef struct stmt {
    handle_t h;
    dbc_t *dbc;
    struct stmt *next;
    db_stmt_t *s;
    int control;                   /* Transaction control: no implicit START. */
    int cursor;                    /* A result set is open. */
    int executed;
    const db_batch_t *batch;
    size_t row;                    /* Current row within batch, when on_row. */
    int on_row;
    SQLINTEGER row_count;
    param_t *params;
    size_t param_room;
    binding_t *bindings;
    size_t binding_room;
    SQLUSMALLINT piece_column;     /* SQLGetData's column and offset in it. */
    size_t piece_offset;
    int piece_done;
    char *json;                    /* A JSONB cell's text, the last one read. */
    size_t json_room;
} stmt_t;

/* ------------------------------------------------------------ diagnostics */

static void clear_diags(handle_t *h)
{
    h->count = 0;
    h->next_error = 0;
}

static void add_diag(handle_t *h, const char *sqlstate, SQLINTEGER native, const char *message)
{
    diag_t *d;
    if (h->count == MAX_DIAGS) return;
    d = &h->diags[h->count++];
    memcpy(d->sqlstate, sqlstate, 5);
    d->sqlstate[5] = '\0';
    d->native = native;
    {
        /* Bounded by hand: strncpy draws truncation warnings. */
        size_t n;
        n = strlen(message);
        if (n > sizeof(d->message) - 1) n = sizeof(d->message) - 1;
        memcpy(d->message, message, n);
        d->message[n] = '\0';
    }
}

static SQLRETURN fail(handle_t *h, const char *sqlstate, const char *message)
{
    add_diag(h, sqlstate, 0, message);
    return SQL_ERROR;
}

/* The engine's error on db, as a diagnostic record of h. */
static SQLRETURN engine_error(handle_t *h, db_t *db)
{
    const db_error_t *e;
    e = db_last_error(db);
    add_diag(h, e->sqlstate[0] && strcmp(e->sqlstate, "00000") ? e->sqlstate : "HY000", (SQLINTEGER)e->code,
             e->message[0] ? e->message : db_status_name(e->code));
    return SQL_ERROR;
}

static SQLRETURN warn(handle_t *h, const char *sqlstate, const char *message)
{
    add_diag(h, sqlstate, 0, message);
    return SQL_SUCCESS_WITH_INFO;
}

static env_t *as_env(SQLHANDLE handle)
{
    env_t *e;
    e = (env_t *)handle;
    return e && e->h.magic == ENV_MAGIC ? e : NULL;
}

static dbc_t *as_dbc(SQLHANDLE handle)
{
    dbc_t *c;
    c = (dbc_t *)handle;
    return c && c->h.magic == DBC_MAGIC ? c : NULL;
}

static stmt_t *as_stmt(SQLHANDLE handle)
{
    stmt_t *s;
    s = (stmt_t *)handle;
    return s && s->h.magic == STMT_MAGIC ? s : NULL;
}

static handle_t *as_handle(SQLSMALLINT type, SQLHANDLE handle)
{
    switch (type) {
    case SQL_HANDLE_ENV: return as_env(handle) ? &as_env(handle)->h : NULL;
    case SQL_HANDLE_DBC: return as_dbc(handle) ? &as_dbc(handle)->h : NULL;
    case SQL_HANDLE_STMT: return as_stmt(handle) ? &as_stmt(handle)->h : NULL;
    default: return NULL;
    }
}

/* A string result: copied with a NUL when room allows; 01004 when cut. */
static SQLRETURN put_string(handle_t *h, const char *text, size_t n, SQLCHAR *out, SQLINTEGER room,
                            SQLINTEGER *length)
{
    size_t copy;
    if (length) *length = (SQLINTEGER)n;
    if (!out || room <= 0) return n ? warn(h, "01004", "string data, right truncation") : SQL_SUCCESS;
    copy = n < (size_t)room ? n : (size_t)room - 1;
    memcpy(out, text, copy);
    out[copy] = '\0';
    return copy < n ? warn(h, "01004", "string data, right truncation") : SQL_SUCCESS;
}

static SQLRETURN put_small_string(handle_t *h, const char *text, SQLCHAR *out, SQLSMALLINT room,
                                  SQLSMALLINT *length)
{
    SQLINTEGER n;
    SQLRETURN rc;
    rc = put_string(h, text, strlen(text), out, room, &n);
    if (length) *length = (SQLSMALLINT)(n > SHRT_MAX ? SHRT_MAX : n);
    return rc;
}

/* A text argument: NUL-terminated (SQL_NTS) or of the given length. */
static int text_length(const SQLCHAR *text, SQLINTEGER length, size_t *out)
{
    if (!text) { *out = 0; return length == 0 || length == SQL_NTS; }
    if (length == SQL_NTS) { *out = strlen((const char *)text); return 1; }
    if (length < 0) return 0;
    *out = (size_t)length;
    return 1;
}

/* ------------------------------------------------------------ handles */

SQLRETURN SQLAllocHandle(SQLSMALLINT type, SQLHANDLE input, SQLHANDLE *output)
{
    if (!output) {
        handle_t *h;
        h = type == SQL_HANDLE_DBC ? as_handle(SQL_HANDLE_ENV, input) :
            type == SQL_HANDLE_STMT ? as_handle(SQL_HANDLE_DBC, input) : NULL;
        if (h) {
            clear_diags(h);
            return fail(h, "HY009", "invalid use of null pointer");
        }
        return SQL_ERROR;
    }
    *output = SQL_NULL_HANDLE;
    if (type == SQL_HANDLE_ENV) {
        env_t *e;
        e = (env_t *)calloc(1, sizeof(*e));
        if (!e) return SQL_ERROR;
        e->h.magic = ENV_MAGIC;
        e->odbc_version = 3;
        *output = e;
        return SQL_SUCCESS;
    }
    if (type == SQL_HANDLE_DBC) {
        env_t *e;
        dbc_t *c;
        e = as_env(input);
        if (!e) return SQL_INVALID_HANDLE;
        clear_diags(&e->h);
        c = (dbc_t *)calloc(1, sizeof(*c));
        if (!c) return fail(&e->h, "HY001", "memory allocation error");
        c->h.magic = DBC_MAGIC;
        c->env = e;
        c->autocommit = 1;
        c->next = e->connections;
        e->connections = c;
        *output = c;
        return SQL_SUCCESS;
    }
    if (type == SQL_HANDLE_STMT) {
        dbc_t *c;
        stmt_t *s;
        c = as_dbc(input);
        if (!c) return SQL_INVALID_HANDLE;
        clear_diags(&c->h);
        if (!c->db) return fail(&c->h, "08003", "connection does not exist");
        s = (stmt_t *)calloc(1, sizeof(*s));
        if (!s) return fail(&c->h, "HY001", "memory allocation error");
        s->h.magic = STMT_MAGIC;
        s->dbc = c;
        s->row_count = -1;
        s->next = c->statements;
        c->statements = s;
        *output = s;
        return SQL_SUCCESS;
    }
    if (type == SQL_HANDLE_DESC) {
        dbc_t *c;
        c = as_dbc(input);
        if (!c) return SQL_INVALID_HANDLE;
        clear_diags(&c->h);
        return fail(&c->h, "HYC00", "descriptor handles are not supported");
    }
    return SQL_ERROR;
}

SQLRETURN SQLAllocEnv(SQLHENV *env)
{
    return SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, env);
}

SQLRETURN SQLAllocConnect(SQLHENV env, SQLHDBC *dbc)
{
    return SQLAllocHandle(SQL_HANDLE_DBC, env, dbc);
}

SQLRETURN SQLAllocStmt(SQLHDBC dbc, SQLHSTMT *stmt)
{
    return SQLAllocHandle(SQL_HANDLE_STMT, dbc, stmt);
}

static void close_cursor(stmt_t *s)
{
    if (s->s) db_reset(s->s);
    s->cursor = 0;
    s->batch = NULL;
    s->on_row = 0;
    s->piece_column = 0;
}

static void drop_statement(stmt_t *s)
{
    stmt_t **link;
    close_cursor(s);
    if (s->s) db_finalize(s->s);
    for (link = &s->dbc->statements; *link; link = &(*link)->next)
        if (*link == s) { *link = s->next; break; }
    free(s->params);
    free(s->bindings);
    free(s->json);
    s->h.magic = 0;
    free(s);
}

SQLRETURN SQLFreeHandle(SQLSMALLINT type, SQLHANDLE handle)
{
    if (type == SQL_HANDLE_ENV) {
        env_t *e;
        e = as_env(handle);
        if (!e) return SQL_INVALID_HANDLE;
        clear_diags(&e->h);
        if (e->connections) return fail(&e->h, "HY010", "function sequence error: connections remain");
        e->h.magic = 0;
        free(e);
        return SQL_SUCCESS;
    }
    if (type == SQL_HANDLE_DBC) {
        dbc_t *c, **link;
        c = as_dbc(handle);
        if (!c) return SQL_INVALID_HANDLE;
        clear_diags(&c->h);
        if (c->db) return fail(&c->h, "HY010", "function sequence error: still connected");
        for (link = &c->env->connections; *link; link = &(*link)->next)
            if (*link == c) { *link = c->next; break; }
        c->h.magic = 0;
        free(c);
        return SQL_SUCCESS;
    }
    if (type == SQL_HANDLE_STMT) {
        stmt_t *s;
        s = as_stmt(handle);
        if (!s) return SQL_INVALID_HANDLE;
        drop_statement(s);
        return SQL_SUCCESS;
    }
    return SQL_INVALID_HANDLE;
}

SQLRETURN SQLFreeEnv(SQLHENV env)
{
    return SQLFreeHandle(SQL_HANDLE_ENV, env);
}

SQLRETURN SQLFreeConnect(SQLHDBC dbc)
{
    return SQLFreeHandle(SQL_HANDLE_DBC, dbc);
}

SQLRETURN SQLFreeStmt(SQLHSTMT stmt, SQLUSMALLINT option)
{
    stmt_t *s;
    size_t i;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    switch (option) {
    case SQL_CLOSE: close_cursor(s); return SQL_SUCCESS;
    case SQL_DROP: drop_statement(s); return SQL_SUCCESS;
    case SQL_UNBIND:
        for (i = 0; i < s->binding_room; i++) s->bindings[i].bound = 0;
        return SQL_SUCCESS;
    case SQL_RESET_PARAMS:
        for (i = 0; i < s->param_room; i++) s->params[i].bound = 0;
        return SQL_SUCCESS;
    default: return fail(&s->h, "HY092", "invalid attribute or option identifier");
    }
}

SQLRETURN SQLSetEnvAttr(SQLHENV env, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length)
{
    env_t *e;
    (void)length;
    e = as_env(env);
    if (!e) return SQL_INVALID_HANDLE;
    clear_diags(&e->h);
    if (attribute == SQL_ATTR_OUTPUT_NTS)
        return (size_t)value == SQL_TRUE ? SQL_SUCCESS : fail(&e->h, "HYC00", "only NUL-terminated output");
    if (attribute == SQL_ATTR_ODBC_VERSION) {
        e->odbc_version = (SQLINTEGER)(size_t)value;
        return SQL_SUCCESS;
    }
    return fail(&e->h, "HY092", "invalid attribute or option identifier");
}

SQLRETURN SQLGetEnvAttr(SQLHENV env, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER buffer_length,
                        SQLINTEGER *length)
{
    env_t *e;
    (void)buffer_length;
    e = as_env(env);
    if (!e) return SQL_INVALID_HANDLE;
    clear_diags(&e->h);
    if (!value) return fail(&e->h, "HY009", "invalid use of null pointer");
    if (attribute == SQL_ATTR_OUTPUT_NTS) *(SQLINTEGER *)value = SQL_TRUE;
    else if (attribute == SQL_ATTR_ODBC_VERSION) *(SQLINTEGER *)value = e->odbc_version;
    else return fail(&e->h, "HY092", "invalid attribute or option identifier");
    if (length) *length = (SQLINTEGER)sizeof(SQLINTEGER);
    return SQL_SUCCESS;
}

/* ------------------------------------------------------------ connections */

/* One statement of text run to completion, for transaction control. */
static db_status_t run_sql(db_t *db, const char *text)
{
    db_stmt_t *s;
    db_status_t status;
    status = db_prepare(db, text, &s);
    if (status != DB_OK) return status;
    status = db_execute(s);
    db_finalize(s);
    return status;
}

SQLRETURN SQLConnect(SQLHDBC dbc, SQLCHAR *server, SQLSMALLINT server_length, SQLCHAR *user,
                     SQLSMALLINT user_length, SQLCHAR *authentication, SQLSMALLINT authentication_length)
{
    dbc_t *c;
    size_t n;
    char name[sizeof(c->server)];
    const char *path;
    db_status_t status;
    (void)user; (void)user_length; (void)authentication; (void)authentication_length;
    c = as_dbc(dbc);
    if (!c) return SQL_INVALID_HANDLE;
    clear_diags(&c->h);
    if (c->db) return fail(&c->h, "08002", "connection name in use");
    if (!text_length(server, server_length, &n)) return fail(&c->h, "HY090", "invalid string or buffer length");
    if (n >= sizeof(name)) return fail(&c->h, "HY090", "server name too long");
    if (n) memcpy(name, server, n);
    name[n] = '\0';
    if (!n || !strcmp(name, ":memory:")) status = db_open(NULL, &c->db);
    else if (!strncmp(name, "live:", 5)) status = db_open_live(NULL, name + 5, &c->db);
    else if (!strncmp(name, "reader:", 7)) status = db_open_live_reader(NULL, name + 7, &c->db);
    else if (!strncmp(name, "snapshot:", 9)) status = db_open_snapshot(NULL, name + 9, &c->db);
    else if (!strncmp(name, "paged:", 6)) status = db_open_snapshot_reader(NULL, name + 6, &c->db);
    else status = db_open_live(NULL, name, &c->db);
    if (status != DB_OK) {
        path = status == DB_BUSY ? "the database is in use by another connection" :
               status == DB_NOMEM ? "memory allocation error" : db_status_name(status);
        c->db = NULL;
        add_diag(&c->h, "08001", (SQLINTEGER)status, path);
        return SQL_ERROR;
    }
    strcpy(c->server, name);
    return SQL_SUCCESS;
}

SQLRETURN SQLDisconnect(SQLHDBC dbc)
{
    dbc_t *c;
    c = as_dbc(dbc);
    if (!c) return SQL_INVALID_HANDLE;
    clear_diags(&c->h);
    if (!c->db) return fail(&c->h, "08003", "connection does not exist");
    if (db_in_transaction(c->db)) return fail(&c->h, "25000", "invalid transaction state: commit or roll back first");
    while (c->statements) drop_statement(c->statements);
    if (db_close(c->db) != DB_OK) return engine_error(&c->h, c->db);
    c->db = NULL;
    c->server[0] = '\0';
    return SQL_SUCCESS;
}

static SQLRETURN end_transaction(dbc_t *c, SQLSMALLINT completion)
{
    stmt_t *s;
    if (!c->db) return fail(&c->h, "08003", "connection does not exist");
    /* Open cursors close, as COMMIT and ROLLBACK close them. */
    for (s = c->statements; s; s = s->next) close_cursor(s);
    if (!db_in_transaction(c->db)) return SQL_SUCCESS;
    if (run_sql(c->db, completion == SQL_COMMIT ? "COMMIT" : "ROLLBACK") != DB_OK)
        return engine_error(&c->h, c->db);
    return SQL_SUCCESS;
}

SQLRETURN SQLEndTran(SQLSMALLINT handle_type, SQLHANDLE handle, SQLSMALLINT completion)
{
    SQLRETURN rc, one;
    if (handle_type == SQL_HANDLE_ENV) {
        env_t *e;
        dbc_t *c;
        e = as_env(handle);
        if (!e) return SQL_INVALID_HANDLE;
        clear_diags(&e->h);
        if (completion != SQL_COMMIT && completion != SQL_ROLLBACK)
            return fail(&e->h, "HY012", "invalid transaction operation code");
        rc = SQL_SUCCESS;
        for (c = e->connections; c; c = c->next) {
            if (!c->db) continue;
            clear_diags(&c->h);
            one = end_transaction(c, completion);
            if (one == SQL_ERROR) {
                add_diag(&e->h, c->h.diags[0].sqlstate, c->h.diags[0].native, c->h.diags[0].message);
                rc = SQL_ERROR;
            }
        }
        return rc;
    }
    if (handle_type == SQL_HANDLE_DBC) {
        dbc_t *c;
        c = as_dbc(handle);
        if (!c) return SQL_INVALID_HANDLE;
        clear_diags(&c->h);
        if (completion != SQL_COMMIT && completion != SQL_ROLLBACK)
            return fail(&c->h, "HY012", "invalid transaction operation code");
        return end_transaction(c, completion);
    }
    return SQL_INVALID_HANDLE;
}

SQLRETURN SQLSetConnectAttr(SQLHDBC dbc, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length)
{
    dbc_t *c;
    size_t on;
    (void)length;
    c = as_dbc(dbc);
    if (!c) return SQL_INVALID_HANDLE;
    clear_diags(&c->h);
    if (attribute != SQL_ATTR_AUTOCOMMIT) return fail(&c->h, "HY092", "invalid attribute or option identifier");
    on = (size_t)value;
    if (on != SQL_AUTOCOMMIT_ON && on != SQL_AUTOCOMMIT_OFF) return fail(&c->h, "HY024", "invalid attribute value");
    /* Turning autocommit on commits the open transaction. */
    if (on && !c->autocommit && c->db && db_in_transaction(c->db)) {
        SQLRETURN rc;
        rc = end_transaction(c, SQL_COMMIT);
        if (rc == SQL_ERROR) return rc;
    }
    c->autocommit = on != 0;
    return SQL_SUCCESS;
}

SQLRETURN SQLGetConnectAttr(SQLHDBC dbc, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER buffer_length,
                            SQLINTEGER *length)
{
    dbc_t *c;
    (void)buffer_length;
    c = as_dbc(dbc);
    if (!c) return SQL_INVALID_HANDLE;
    clear_diags(&c->h);
    if (!value) return fail(&c->h, "HY009", "invalid use of null pointer");
    if (attribute != SQL_ATTR_AUTOCOMMIT) return fail(&c->h, "HY092", "invalid attribute or option identifier");
    *(SQLUINTEGER *)value = c->autocommit ? SQL_AUTOCOMMIT_ON : SQL_AUTOCOMMIT_OFF;
    if (length) *length = (SQLINTEGER)sizeof(SQLUINTEGER);
    return SQL_SUCCESS;
}

SQLRETURN SQLGetInfo(SQLHDBC dbc, SQLUSMALLINT type, SQLPOINTER value, SQLSMALLINT buffer_length,
                     SQLSMALLINT *length)
{
    dbc_t *c;
    const char *text;
    char version[64];
    c = as_dbc(dbc);
    if (!c) return SQL_INVALID_HANDLE;
    clear_diags(&c->h);
    text = NULL;
    switch (type) {
    case SQL_DBMS_NAME: text = "DSA DB"; break;
    case SQL_DBMS_VER: sprintf(version, "00.00.0000 %.40s", db_version()); text = version; break;
    case SQL_DATA_SOURCE_NAME: case SQL_SERVER_NAME: text = c->server; break;
    case SQL_IDENTIFIER_QUOTE_CHAR: text = "\""; break;
    case SQL_MAX_COLUMN_NAME_LEN: case SQL_TXN_CAPABLE:
        if (!value) return fail(&c->h, "HY009", "invalid use of null pointer");
        *(SQLUSMALLINT *)value = (SQLUSMALLINT)(type == SQL_TXN_CAPABLE ? SQL_TC_ALL : 128);
        if (length) *length = (SQLSMALLINT)sizeof(SQLUSMALLINT);
        return SQL_SUCCESS;
    case SQL_DEFAULT_TXN_ISOLATION:
        if (!value) return fail(&c->h, "HY009", "invalid use of null pointer");
        *(SQLUINTEGER *)value = (SQLUINTEGER)1 << DSADB_DEFAULT_TRANSACTION_ISOLATION;
        if (length) *length = (SQLSMALLINT)sizeof(SQLUINTEGER);
        return SQL_SUCCESS;
    default: return fail(&c->h, "HY096", "information type out of range");
    }
    return put_small_string(&c->h, text, (SQLCHAR *)value, buffer_length, length);
}

static const SQLUSMALLINT supported_functions[] = {
    SQL_API_SQLALLOCHANDLE, SQL_API_SQLBINDCOL, SQL_API_SQLBINDPARAMETER, SQL_API_SQLCANCEL,
    SQL_API_SQLCLOSECURSOR, SQL_API_SQLCOLATTRIBUTE, SQL_API_SQLCOLUMNS, SQL_API_SQLCONNECT,
    SQL_API_SQLDESCRIBECOL, SQL_API_SQLDISCONNECT, SQL_API_SQLENDTRAN, SQL_API_SQLEXECDIRECT,
    SQL_API_SQLEXECUTE, SQL_API_SQLFETCH, SQL_API_SQLFETCHSCROLL, SQL_API_SQLFREEHANDLE, SQL_API_SQLFREESTMT,
    SQL_API_SQLGETCONNECTATTR, SQL_API_SQLGETDATA, SQL_API_SQLGETDIAGFIELD, SQL_API_SQLGETDIAGREC,
    SQL_API_SQLGETENVATTR, SQL_API_SQLGETFUNCTIONS, SQL_API_SQLGETINFO, SQL_API_SQLGETSTMTATTR,
    SQL_API_SQLMORERESULTS, SQL_API_SQLNUMPARAMS, SQL_API_SQLNUMRESULTCOLS, SQL_API_SQLPREPARE,
    SQL_API_SQLPRIMARYKEYS, SQL_API_SQLROWCOUNT, SQL_API_SQLSETCONNECTATTR, SQL_API_SQLSETENVATTR,
    SQL_API_SQLSETSTMTATTR, SQL_API_SQLTABLES
};

SQLRETURN SQLGetFunctions(SQLHDBC dbc, SQLUSMALLINT function, SQLUSMALLINT *supported)
{
    dbc_t *c;
    size_t i, n;
    c = as_dbc(dbc);
    if (!c) return SQL_INVALID_HANDLE;
    clear_diags(&c->h);
    if (!supported) return fail(&c->h, "HY009", "invalid use of null pointer");
    n = sizeof(supported_functions) / sizeof(supported_functions[0]);
    if (function == SQL_API_ALL_FUNCTIONS) {
        /* One flag for each function number below 100. */
        for (i = 0; i < 100; i++) supported[i] = SQL_FALSE;
        for (i = 0; i < n; i++)
            if (supported_functions[i] < 100) supported[supported_functions[i]] = SQL_TRUE;
        return SQL_SUCCESS;
    }
    *supported = SQL_FALSE;
    for (i = 0; i < n; i++)
        if (supported_functions[i] == function) *supported = SQL_TRUE;
    return SQL_SUCCESS;
}

/* ------------------------------------------------------------ statements */

static int same_word(const char *text, size_t n, const char *word);

/* Whether text starts with a word that controls transactions itself. */
static int controls_transaction(const char *text, size_t n)
{
    static const char *const words[] = { "START", "BEGIN", "COMMIT", "ROLLBACK", "SAVEPOINT", "RELEASE", "SET" };
    size_t i, k, w;
    for (i = 0; i < n && isspace((unsigned char)text[i]); i++) {}
    for (w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
        for (k = 0; words[w][k] && i + k < n && toupper((unsigned char)text[i + k]) == words[w][k]; k++) {}
        if (!words[w][k] && (i + k == n || !isalnum((unsigned char)text[i + k]))) {
            if (w + 1 < sizeof(words) / sizeof(words[0])) return 1;
            /* SET TRANSACTION, not SET SCHEMA and the like. */
            for (i += k; i < n && isspace((unsigned char)text[i]); i++) {}
            return n - i >= 11 && same_word(text + i, 11, "TRANSACTION");
        }
    }
    return 0;
}

static SQLRETURN prepare_text(stmt_t *s, const char *text, size_t n)
{
    char *copy;
    db_status_t status;
    db_stmt_t *prepared;
    close_cursor(s);
    if (s->s) { db_finalize(s->s); s->s = NULL; }
    s->executed = 0;
    s->row_count = -1;
    copy = (char *)malloc(n + 1);
    if (!copy) return fail(&s->h, "HY001", "memory allocation error");
    memcpy(copy, text, n);
    copy[n] = '\0';
    status = db_prepare(s->dbc->db, copy, &prepared);
    free(copy);
    if (status != DB_OK) return engine_error(&s->h, s->dbc->db);
    s->s = prepared;
    s->control = controls_transaction(text, n);
    return SQL_SUCCESS;
}

SQLRETURN SQLPrepare(SQLHSTMT stmt, SQLCHAR *text, SQLINTEGER length)
{
    stmt_t *s;
    size_t n;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (!text) return fail(&s->h, "HY009", "invalid use of null pointer");
    if (!text_length(text, length, &n)) return fail(&s->h, "HY090", "invalid string or buffer length");
    if (s->cursor) return fail(&s->h, "24000", "invalid cursor state");
    return prepare_text(s, (const char *)text, n);
}

static int parse_long(const char *text, size_t n, long *out)
{
    char buffer[64], *end;
    if (n == 0 || n >= sizeof(buffer)) return 0;
    memcpy(buffer, text, n);
    buffer[n] = '\0';
    errno = 0;
    *out = strtol(buffer, &end, 10);
    while (*end == ' ') end++;
    return errno == 0 && *end == '\0' && end != buffer;
}

static int parse_double(const char *text, size_t n, double *out)
{
    char buffer[128], *end;
    if (n == 0 || n >= sizeof(buffer)) return 0;
    memcpy(buffer, text, n);
    buffer[n] = '\0';
    errno = 0;
    *out = strtod(buffer, &end);
    while (*end == ' ') end++;
    return *end == '\0' && end != buffer && errno != ERANGE;
}

static int same_word(const char *text, size_t n, const char *word)
{
    size_t i;
    if (strlen(word) != n) return 0;
    for (i = 0; i < n; i++)
        if (toupper((unsigned char)text[i]) != word[i]) return 0;
    return 1;
}

/* One bound parameter, as its C buffer holds it now, bound as its SQL
 * type asks. */
static SQLRETURN bind_one(stmt_t *s, size_t number, const param_t *p)
{
    db_stmt_t *q;
    db_status_t status;
    SQLINTEGER indicator;
    q = s->s;
    indicator = p->indicator ? *p->indicator : SQL_NTS;
    if (indicator == SQL_NULL_DATA) status = db_bind_null(q, number);
    else if (indicator == SQL_DATA_AT_EXEC || indicator <= -100)
        return fail(&s->h, "HYC00", "data at execution is not supported");
    else if (!p->value) return fail(&s->h, "HY009", "invalid use of null pointer");
    else if (p->c_type == SQL_C_CHAR || p->c_type == SQL_C_BINARY) {
        const char *text;
        size_t n;
        char buffer[128];
        text = (const char *)p->value;
        if (indicator == SQL_NTS) {
            if (p->c_type == SQL_C_BINARY) return fail(&s->h, "HY090", "a binary parameter needs its length");
            n = strlen(text);
        } else if (indicator < 0) return fail(&s->h, "HY090", "invalid string or buffer length");
        else n = (size_t)indicator;
        if (p->c_type == SQL_C_BINARY || p->sql_type == SQL_BINARY || p->sql_type == SQL_VARBINARY ||
            p->sql_type == SQL_BLOB)
            status = db_bind_blob(q, number, text, n);
        else switch (p->sql_type) {
        case SQL_INTEGER: case SQL_SMALLINT: {
            long v;
            if (!parse_long(text, n, &v)) return fail(&s->h, "22018", "invalid character value for cast");
            status = db_bind_integer(q, number, v);
            break;
        }
        case SQL_DOUBLE: case SQL_FLOAT: case SQL_REAL: {
            double v;
            if (!parse_double(text, n, &v)) return fail(&s->h, "22018", "invalid character value for cast");
            status = db_bind_double(q, number, v);
            break;
        }
        case SQL_BOOLEAN:
            if (same_word(text, n, "TRUE") || same_word(text, n, "1")) status = db_bind_boolean(q, number, 1);
            else if (same_word(text, n, "FALSE") || same_word(text, n, "0")) status = db_bind_boolean(q, number, 0);
            else if (same_word(text, n, "UNKNOWN")) status = db_bind_null(q, number);
            else return fail(&s->h, "22018", "invalid character value for cast");
            break;
        case SQL_BIGINT: case SQL_DECIMAL: case SQL_NUMERIC:
        case SQL_TYPE_DATE: case SQL_TYPE_TIME: case SQL_TYPE_TIMESTAMP:
        case SQL_TYPE_TIME_WITH_TIMEZONE: case SQL_TYPE_TIMESTAMP_WITH_TIMEZONE:
            if (n >= sizeof(buffer)) return fail(&s->h, "22018", "invalid character value for cast");
            memcpy(buffer, text, n);
            buffer[n] = '\0';
            status = p->sql_type == SQL_BIGINT ? db_bind_bigint(q, number, buffer) :
                     p->sql_type == SQL_TYPE_DATE ? db_bind_date(q, number, buffer) :
                     p->sql_type == SQL_TYPE_TIME || p->sql_type == SQL_TYPE_TIME_WITH_TIMEZONE ?
                         db_bind_time(q, number, buffer) :
                     p->sql_type == SQL_TYPE_TIMESTAMP || p->sql_type == SQL_TYPE_TIMESTAMP_WITH_TIMEZONE ?
                         db_bind_timestamp(q, number, buffer) :
                     db_bind_decimal(q, number, buffer);
            break;
        default:
            status = db_bind_text(q, number, text, n);
            break;
        }
    } else if (p->c_type == SQL_C_INTEGER || p->c_type == SQL_C_SMALLINT || p->c_type == SQL_C_BIT) {
        long v;
        char buffer[32];
        v = p->c_type == SQL_C_INTEGER ? (long)*(const SQLINTEGER *)p->value :
            p->c_type == SQL_C_SMALLINT ? (long)*(const SQLSMALLINT *)p->value :
            (long)*(const unsigned char *)p->value;
        switch (p->sql_type) {
        case SQL_DOUBLE: case SQL_FLOAT: case SQL_REAL: status = db_bind_double(q, number, (double)v); break;
        case SQL_BOOLEAN: status = db_bind_boolean(q, number, v != 0); break;
        case SQL_BIGINT: case SQL_DECIMAL: case SQL_NUMERIC:
            sprintf(buffer, "%ld", v);
            status = p->sql_type == SQL_BIGINT ? db_bind_bigint(q, number, buffer) : db_bind_decimal(q, number, buffer);
            break;
        case SQL_CHAR: case SQL_VARCHAR: case SQL_CLOB:
            sprintf(buffer, "%ld", v);
            status = db_bind_text(q, number, buffer, strlen(buffer));
            break;
        default:
            if (p->c_type == SQL_C_BIT && p->sql_type != SQL_INTEGER && p->sql_type != SQL_SMALLINT)
                status = db_bind_boolean(q, number, v != 0);
            else status = db_bind_integer(q, number, v);
            break;
        }
    } else if (p->c_type == SQL_C_DOUBLE || p->c_type == SQL_C_REAL) {
        double v;
        char buffer[40];
        v = p->c_type == SQL_C_DOUBLE ? *(const SQLDOUBLE *)p->value : (double)*(const SQLREAL *)p->value;
        if (p->sql_type == SQL_CHAR || p->sql_type == SQL_VARCHAR || p->sql_type == SQL_CLOB) {
            sprintf(buffer, "%.17g", v);
            status = db_bind_text(q, number, buffer, strlen(buffer));
        } else if ((p->sql_type == SQL_INTEGER || p->sql_type == SQL_SMALLINT) && v == floor(v) &&
                   v >= (double)DB_INTEGER_MIN && v <= (double)DB_INTEGER_MAX)
            status = db_bind_integer(q, number, (long)v);
        else status = db_bind_double(q, number, v);
    } else return fail(&s->h, "HY003", "invalid application buffer type");
    if (status != DB_OK) return engine_error(&s->h, s->dbc->db);
    return SQL_SUCCESS;
}

static SQLRETURN execute(stmt_t *s)
{
    size_t i, n;
    db_status_t status;
    SQLRETURN rc;
    n = db_parameter_count(s->s);
    for (i = 0; i < n; i++)
        if (i >= s->param_room || !s->params[i].bound)
            return fail(&s->h, "07002", "COUNT field incorrect: a parameter is not bound");
    for (i = 0; i < n; i++) {
        rc = bind_one(s, i + 1, &s->params[i]);
        if (rc == SQL_ERROR) return rc;
    }
    /* Without autocommit, statements run inside a transaction the
     * application ends with SQLEndTran. */
    if (!s->dbc->autocommit && !s->control && !db_in_transaction(s->dbc->db) &&
        run_sql(s->dbc->db, "START TRANSACTION") != DB_OK)
        return engine_error(&s->h, s->dbc->db);
    status = db_execute(s->s);
    if (status != DB_OK && status != DB_DONE) return engine_error(&s->h, s->dbc->db);
    s->executed = 1;
    s->piece_column = 0;
    if (db_column_count(s->s)) {
        s->cursor = 1;
        s->batch = NULL;
        s->on_row = 0;
        s->row_count = -1;
    } else {
        s->row_count = (SQLINTEGER)db_changes(s->s);
    }
    return SQL_SUCCESS;
}

SQLRETURN SQLExecute(SQLHSTMT stmt)
{
    stmt_t *s;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (!s->s) return fail(&s->h, "HY010", "function sequence error: no prepared statement");
    if (s->cursor) return fail(&s->h, "24000", "invalid cursor state");
    return execute(s);
}

SQLRETURN SQLExecDirect(SQLHSTMT stmt, SQLCHAR *text, SQLINTEGER length)
{
    stmt_t *s;
    size_t n;
    SQLRETURN rc;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (!text) return fail(&s->h, "HY009", "invalid use of null pointer");
    if (!text_length(text, length, &n)) return fail(&s->h, "HY090", "invalid string or buffer length");
    if (s->cursor) return fail(&s->h, "24000", "invalid cursor state");
    rc = prepare_text(s, (const char *)text, n);
    return rc == SQL_ERROR ? rc : execute(s);
}

SQLRETURN SQLNumParams(SQLHSTMT stmt, SQLSMALLINT *count)
{
    stmt_t *s;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (!s->s) return fail(&s->h, "HY010", "function sequence error: no prepared statement");
    if (count) *count = (SQLSMALLINT)db_parameter_count(s->s);
    return SQL_SUCCESS;
}

static int grow(void **items, size_t *room, size_t need, size_t size)
{
    void *grown;
    size_t n;
    if (need <= *room) return 1;
    n = *room ? *room : 8;
    while (n < need) n *= 2;
    grown = realloc(*items, n * size);
    if (!grown) return 0;
    memset((char *)grown + *room * size, 0, (n - *room) * size);
    *items = grown;
    *room = n;
    return 1;
}

static int c_type_known(SQLSMALLINT type)
{
    return type == SQL_C_CHAR || type == SQL_C_INTEGER || type == SQL_C_SMALLINT || type == SQL_C_DOUBLE ||
           type == SQL_C_REAL || type == SQL_C_BINARY || type == SQL_C_BIT || type == SQL_C_DEFAULT;
}

SQLRETURN SQLBindParameter(SQLHSTMT stmt, SQLUSMALLINT number, SQLSMALLINT direction, SQLSMALLINT value_type,
                           SQLSMALLINT parameter_type, SQLUINTEGER column_size, SQLSMALLINT decimal_digits,
                           SQLPOINTER value, SQLINTEGER buffer_length, SQLINTEGER *length_or_indicator)
{
    stmt_t *s;
    param_t *p;
    (void)column_size; (void)decimal_digits;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (number == 0) return fail(&s->h, "07009", "invalid descriptor index");
    if (direction != SQL_PARAM_INPUT) return fail(&s->h, "HYC00", "only input parameters are supported");
    if (value_type == SQL_C_DEFAULT)
        value_type = parameter_type == SQL_INTEGER || parameter_type == SQL_SMALLINT ? SQL_C_INTEGER :
                     parameter_type == SQL_DOUBLE || parameter_type == SQL_FLOAT || parameter_type == SQL_REAL ?
                     SQL_C_DOUBLE : parameter_type == SQL_BINARY || parameter_type == SQL_VARBINARY ||
                     parameter_type == SQL_BLOB ? SQL_C_BINARY : SQL_C_CHAR;
    if (!c_type_known(value_type)) return fail(&s->h, "HY003", "invalid application buffer type");
    if (!grow((void **)&s->params, &s->param_room, number, sizeof(*s->params)))
        return fail(&s->h, "HY001", "memory allocation error");
    p = &s->params[number - 1];
    p->bound = 1;
    p->c_type = value_type;
    p->sql_type = parameter_type;
    p->value = value;
    p->buffer_length = buffer_length;
    p->indicator = length_or_indicator;
    return SQL_SUCCESS;
}

/* ------------------------------------------------------------ results */

static SQLSMALLINT sql_type_of(db_type_t type)
{
    if ((int)type >= DB_ARRAY && (int)type < DB_MULTISET) return SQL_ARRAY;
    switch (type) {
    case DB_INTEGER: return SQL_INTEGER;
    case DB_BOOLEAN: return SQL_BOOLEAN;
    case DB_TEXT: return SQL_VARCHAR;
    case DB_BIGINT: return SQL_BIGINT;
    case DB_DECIMAL: return SQL_DECIMAL;
    case DB_DATE: return SQL_TYPE_DATE;
    case DB_TIME: return SQL_TYPE_TIME;
    case DB_TIMESTAMP: return SQL_TYPE_TIMESTAMP;
    case DB_TIME_TZ: return SQL_TYPE_TIME_WITH_TIMEZONE;
    case DB_TIMESTAMP_TZ: return SQL_TYPE_TIMESTAMP_WITH_TIMEZONE;
    case DB_DOUBLE: return SQL_DOUBLE;
    case DB_INTERVAL_YM: return SQL_INTERVAL_YEAR_TO_MONTH;
    case DB_INTERVAL_DT: return SQL_INTERVAL_DAY_TO_SECOND;
    case DB_BINARY: return SQL_VARBINARY;
    case DB_JSONB: case DB_RECORD: return SQL_VARCHAR;
    default: return (SQLSMALLINT)((int)type >= DB_MULTISET ? SQL_MULTISET : SQL_UNKNOWN_TYPE);
    }
}

static SQLUINTEGER column_size_of(db_type_t type)
{
    switch (type) {
    case DB_INTEGER: return 10;
    case DB_BOOLEAN: return 1;
    case DB_BIGINT: return 19;
    case DB_DECIMAL: return 38;
    case DB_DOUBLE: return 15;
    case DB_DATE: return 10;
    case DB_TIME: return 15;
    case DB_TIMESTAMP: return 26;
    case DB_TIME_TZ: return 21;
    case DB_TIMESTAMP_TZ: return 32;
    default: return 0;
    }
}

static SQLRETURN check_column(stmt_t *s, SQLUSMALLINT column)
{
    if (!s->s) return fail(&s->h, "HY010", "function sequence error: no prepared statement");
    if (column == 0 || column > db_column_count(s->s)) return fail(&s->h, "07009", "invalid descriptor index");
    return SQL_SUCCESS;
}

SQLRETURN SQLNumResultCols(SQLHSTMT stmt, SQLSMALLINT *count)
{
    stmt_t *s;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (!s->s) return fail(&s->h, "HY010", "function sequence error: no prepared statement");
    if (count) *count = (SQLSMALLINT)db_column_count(s->s);
    return SQL_SUCCESS;
}

/* The column's type: the fetched vector's, else the prepared one's. */
static db_type_t result_type(const stmt_t *s, SQLUSMALLINT column)
{
    if (s->batch && column <= s->batch->column_count) return s->batch->columns[column - 1].type;
    return db_column_type(s->s, column - 1);
}

SQLRETURN SQLDescribeCol(SQLHSTMT stmt, SQLUSMALLINT column, SQLCHAR *name, SQLSMALLINT buffer_length,
                         SQLSMALLINT *name_length, SQLSMALLINT *data_type, SQLUINTEGER *column_size,
                         SQLSMALLINT *decimal_digits, SQLSMALLINT *nullable)
{
    stmt_t *s;
    db_type_t type;
    const char *label;
    SQLRETURN rc;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    rc = check_column(s, column);
    if (rc != SQL_SUCCESS) return rc;
    type = result_type(s, column);
    label = db_column_name(s->s, column - 1);
    if (data_type) *data_type = sql_type_of(type);
    if (column_size) *column_size = column_size_of(type);
    if (decimal_digits) *decimal_digits = (SQLSMALLINT)(type == DB_TIME || type == DB_TIMESTAMP ? 6 : 0);
    if (nullable) *nullable = SQL_NULLABLE_UNKNOWN;
    return put_small_string(&s->h, label ? label : "", name, buffer_length, name_length);
}

SQLRETURN SQLColAttribute(SQLHSTMT stmt, SQLUSMALLINT column, SQLUSMALLINT field, SQLPOINTER character,
                          SQLSMALLINT buffer_length, SQLSMALLINT *string_length, SQLPOINTER numeric)
{
    stmt_t *s;
    db_type_t type;
    const char *label;
    SQLRETURN rc;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (field == SQL_DESC_COUNT) {
        if (!s->s) return fail(&s->h, "HY010", "function sequence error: no prepared statement");
        if (numeric) *(SQLINTEGER *)numeric = (SQLINTEGER)db_column_count(s->s);
        return SQL_SUCCESS;
    }
    rc = check_column(s, column);
    if (rc != SQL_SUCCESS) return rc;
    type = result_type(s, column);
    switch (field) {
    case SQL_DESC_NAME:
        label = db_column_name(s->s, column - 1);
        return put_small_string(&s->h, label ? label : "", (SQLCHAR *)character, buffer_length, string_length);
    case SQL_DESC_TYPE:
        if (numeric) *(SQLINTEGER *)numeric = sql_type_of(type);
        return SQL_SUCCESS;
    case SQL_DESC_LENGTH: case SQL_DESC_PRECISION:
        if (numeric) *(SQLINTEGER *)numeric = (SQLINTEGER)column_size_of(type);
        return SQL_SUCCESS;
    case SQL_DESC_SCALE:
        if (numeric) *(SQLINTEGER *)numeric = 0;
        return SQL_SUCCESS;
    case SQL_DESC_NULLABLE:
        if (numeric) *(SQLINTEGER *)numeric = SQL_NULLABLE_UNKNOWN;
        return SQL_SUCCESS;
    default: return fail(&s->h, "HY091", "invalid descriptor field identifier");
    }
}

SQLRETURN SQLBindCol(SQLHSTMT stmt, SQLUSMALLINT column, SQLSMALLINT target_type, SQLPOINTER target,
                     SQLINTEGER buffer_length, SQLINTEGER *length_or_indicator)
{
    stmt_t *s;
    binding_t *b;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (column == 0) return fail(&s->h, "07009", "invalid descriptor index");
    if (!c_type_known(target_type)) return fail(&s->h, "HY003", "invalid application buffer type");
    if (buffer_length < 0) return fail(&s->h, "HY090", "invalid string or buffer length");
    if (!grow((void **)&s->bindings, &s->binding_room, column, sizeof(*s->bindings)))
        return fail(&s->h, "HY001", "memory allocation error");
    b = &s->bindings[column - 1];
    /* A NULL target unbinds the column. */
    b->bound = target != NULL;
    b->c_type = target_type;
    b->target = target;
    b->length = buffer_length;
    b->indicator = length_or_indicator;
    return SQL_SUCCESS;
}

/* v in decimal, into out (at least 24 bytes); its length. */
static size_t format_long(char *out, long v)
{
    char digits[24];
    unsigned long magnitude;
    size_t n, k;
    magnitude = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;
    n = 0;
    do {
        digits[n++] = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude);
    k = 0;
    if (v < 0) out[k++] = '-';
    while (n) out[k++] = digits[--n];
    out[k] = '\0';
    return k;
}

/* The value of column (one-based) in the current row as text: a view
 * into the batch, or the integer or boolean spelled into buffer. */
static int cell_text(stmt_t *s, SQLUSMALLINT column, char *buffer, const char **text, size_t *n)
{
    const db_vector_t *v;
    v = &s->batch->columns[column - 1];
    if (!v->valid[s->row]) return 0;
    if (v->type == DB_JSONB || v->type == DB_RECORD) {
        /* A document as its JSON text, a composite value as its text. */
        size_t length;
        length = v->type == DB_RECORD ? db_record_pg_text(&v->texts[s->row], NULL, 0) :
                 db_jsonb_view_text(&v->texts[s->row], NULL, 0);
        if (length + 1 > s->json_room) {
            char *grown;
            grown = (char *)realloc(s->json, length + 1);
            if (!grown) {
                *text = "";
                *n = 0;
                return 1;
            }
            s->json = grown;
            s->json_room = length + 1;
        }
        *n = v->type == DB_RECORD ? db_record_pg_text(&v->texts[s->row], s->json, length) :
             db_jsonb_view_text(&v->texts[s->row], s->json, length + 1);
        s->json[*n] = '\0';
        *text = s->json;
    } else if (v->type == DB_INTEGER) {
        *n = format_long(buffer, v->integers[s->row]);
        *text = buffer;
    } else if (v->type == DB_BOOLEAN) {
        *text = v->integers[s->row] ? "TRUE" : "FALSE";
        *n = strlen(*text);
    } else {
        *text = v->texts[s->row].data;
        *n = v->texts[s->row].size;
    }
    return 1;
}

/* Convert the current row's column into a C buffer; offset > 0 continues
 * a character or binary value from there (SQLGetData). *consumed gets
 * the bytes this call delivered. */
static SQLRETURN deliver(stmt_t *s, SQLUSMALLINT column, SQLSMALLINT c_type, SQLPOINTER target,
                         SQLINTEGER room, SQLINTEGER *indicator, size_t offset, size_t *consumed)
{
    const db_vector_t *v;
    const char *text;
    char buffer[40];
    size_t n;
    v = &s->batch->columns[column - 1];
    *consumed = 0;
    if (!v->valid[s->row]) {
        if (!indicator) return fail(&s->h, "22002", "indicator variable required but not supplied");
        *indicator = SQL_NULL_DATA;
        return SQL_SUCCESS;
    }
    if (c_type == SQL_C_DEFAULT)
        c_type = v->type == DB_INTEGER ? SQL_C_INTEGER : v->type == DB_BOOLEAN ? SQL_C_BIT :
                 v->type == DB_DOUBLE ? SQL_C_DOUBLE : v->type == DB_BINARY ? SQL_C_BINARY : SQL_C_CHAR;
    if (!target) return fail(&s->h, "HY009", "invalid use of null pointer");
    if (c_type == SQL_C_CHAR || c_type == SQL_C_BINARY) {
        static const char hex[] = "0123456789ABCDEF";
        size_t copy, total, i, cap;
        (void)cell_text(s, column, buffer, &text, &n);
        if (c_type == SQL_C_BINARY && v->type == DB_INTEGER) {
            SQLINTEGER raw;
            raw = (SQLINTEGER)v->integers[s->row];
            text = (const char *)&raw;
            n = sizeof(raw);
            if (offset >= n) return SQL_NO_DATA;
            copy = (size_t)room < n - offset ? (size_t)room : n - offset;
            memcpy(target, text + offset, copy);
            *consumed = copy;
            if (indicator) *indicator = (SQLINTEGER)(n - offset);
            return copy < n - offset ? warn(&s->h, "01004", "string data, right truncation") : SQL_SUCCESS;
        }
        if (c_type == SQL_C_CHAR && v->type == DB_BINARY) {
            /* Octets as two hexadecimal digits each. */
            total = 2 * n;
            if (offset && offset >= total) return SQL_NO_DATA;
            cap = room > 0 ? (size_t)room - 1 : 0;
            copy = cap < total - offset ? cap : total - offset;
            for (i = 0; i < copy; i++) {
                unsigned char byte;
                byte = (unsigned char)text[(offset + i) / 2];
                ((char *)target)[i] = hex[(offset + i) % 2 ? byte & 15 : byte >> 4];
            }
            if (room > 0) ((char *)target)[copy] = '\0';
            *consumed = copy;
            if (indicator) *indicator = (SQLINTEGER)(total - offset);
            return copy < total - offset ? warn(&s->h, "01004", "string data, right truncation") : SQL_SUCCESS;
        }
        if (offset && offset >= n) return SQL_NO_DATA;
        total = n - offset;
        cap = c_type == SQL_C_CHAR ? (room > 0 ? (size_t)room - 1 : 0) : (size_t)room;
        copy = cap < total ? cap : total;
        memcpy(target, text + offset, copy);
        if (c_type == SQL_C_CHAR && room > 0) ((char *)target)[copy] = '\0';
        *consumed = copy;
        if (indicator) *indicator = (SQLINTEGER)total;
        return copy < total ? warn(&s->h, "01004", "string data, right truncation") : SQL_SUCCESS;
    }
    if (offset) return SQL_NO_DATA;
    if (c_type == SQL_C_INTEGER || c_type == SQL_C_SMALLINT || c_type == SQL_C_BIT) {
        double d;
        long whole;
        int fractional;
        fractional = 0;
        if (v->type == DB_INTEGER || v->type == DB_BOOLEAN) whole = v->integers[s->row];
        else {
            (void)cell_text(s, column, buffer, &text, &n);
            if (v->type == DB_TEXT && n && n < 6 && (same_word(text, n, "TRUE") || same_word(text, n, "FALSE")))
                whole = same_word(text, n, "TRUE");
            else {
                if (!parse_double(text, n, &d)) return fail(&s->h, "22018", "invalid character value for cast");
                if (d >= (double)LONG_MAX || d <= (double)LONG_MIN)
                    return fail(&s->h, "22003", "numeric value out of range");
                whole = (long)d;
                fractional = (double)whole != d;
            }
        }
        if (c_type == SQL_C_INTEGER) {
            if (whole > 2147483647L || whole < -2147483647L - 1L)
                return fail(&s->h, "22003", "numeric value out of range");
            *(SQLINTEGER *)target = (SQLINTEGER)whole;
            if (indicator) *indicator = (SQLINTEGER)sizeof(SQLINTEGER);
        } else if (c_type == SQL_C_SMALLINT) {
            if (whole > SHRT_MAX || whole < SHRT_MIN) return fail(&s->h, "22003", "numeric value out of range");
            *(SQLSMALLINT *)target = (SQLSMALLINT)whole;
            if (indicator) *indicator = (SQLINTEGER)sizeof(SQLSMALLINT);
        } else {
            if (whole != 0 && whole != 1) return fail(&s->h, "22003", "numeric value out of range");
            *(unsigned char *)target = (unsigned char)whole;
            if (indicator) *indicator = 1;
        }
        return fractional ? warn(&s->h, "01S07", "fractional truncation") : SQL_SUCCESS;
    }
    /* SQL_C_DOUBLE and SQL_C_REAL */
    {
        double d;
        if (v->type == DB_INTEGER || v->type == DB_BOOLEAN) d = (double)v->integers[s->row];
        else {
            (void)cell_text(s, column, buffer, &text, &n);
            if (!parse_double(text, n, &d)) return fail(&s->h, "22018", "invalid character value for cast");
        }
        if (c_type == SQL_C_DOUBLE) {
            *(SQLDOUBLE *)target = d;
            if (indicator) *indicator = (SQLINTEGER)sizeof(SQLDOUBLE);
        } else {
            if (fabs(d) > 3.402823466e38) return fail(&s->h, "22003", "numeric value out of range");
            *(SQLREAL *)target = (SQLREAL)d;
            if (indicator) *indicator = (SQLINTEGER)sizeof(SQLREAL);
        }
        return SQL_SUCCESS;
    }
}

SQLRETURN SQLFetch(SQLHSTMT stmt)
{
    stmt_t *s;
    db_status_t status;
    size_t i, consumed;
    SQLRETURN rc, one;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (!s->cursor) return fail(&s->h, "24000", "invalid cursor state");
    s->piece_column = 0;
    if (s->batch && s->on_row && s->row + 1 < s->batch->row_count) s->row++;
    else {
        if (s->batch && !s->on_row && s->batch->row_count == 0) return SQL_NO_DATA;
        status = db_next(s->s, &s->batch);
        if (status == DB_DONE) {
            s->on_row = 0;
            s->batch = NULL;
            return SQL_NO_DATA;
        }
        if (status != DB_ROW) {
            s->on_row = 0;
            s->batch = NULL;
            return engine_error(&s->h, s->dbc->db);
        }
        if (s->batch->row_count == 0) { s->on_row = 0; return SQL_NO_DATA; }
        s->row = 0;
    }
    s->on_row = 1;
    rc = SQL_SUCCESS;
    for (i = 0; i < s->binding_room && i < s->batch->column_count; i++) {
        const binding_t *b;
        b = &s->bindings[i];
        if (!b->bound) continue;
        one = deliver(s, (SQLUSMALLINT)(i + 1), b->c_type, b->target, b->length, b->indicator, 0, &consumed);
        if (one == SQL_ERROR) rc = SQL_ERROR;
        else if (one == SQL_SUCCESS_WITH_INFO && rc == SQL_SUCCESS) rc = SQL_SUCCESS_WITH_INFO;
    }
    return rc;
}

SQLRETURN SQLFetchScroll(SQLHSTMT stmt, SQLSMALLINT orientation, SQLINTEGER offset)
{
    stmt_t *s;
    (void)offset;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    if (orientation != SQL_FETCH_NEXT) {
        clear_diags(&s->h);
        return fail(&s->h, "HY106", "fetch type out of range: the cursor is forward-only");
    }
    return SQLFetch(stmt);
}

SQLRETURN SQLGetData(SQLHSTMT stmt, SQLUSMALLINT column, SQLSMALLINT target_type, SQLPOINTER target,
                     SQLINTEGER buffer_length, SQLINTEGER *length_or_indicator)
{
    stmt_t *s;
    size_t offset, consumed;
    SQLRETURN rc;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (!s->cursor || !s->on_row) return fail(&s->h, "24000", "invalid cursor state");
    if (column == 0 || column > s->batch->column_count) return fail(&s->h, "07009", "invalid descriptor index");
    if (!c_type_known(target_type)) return fail(&s->h, "HY003", "invalid application buffer type");
    if (buffer_length < 0) return fail(&s->h, "HY090", "invalid string or buffer length");
    /* Pieces continue while the same column is read again. */
    if (s->piece_column == column) {
        if (s->piece_done) return SQL_NO_DATA;
        offset = s->piece_offset;
    } else offset = 0;
    rc = deliver(s, column, target_type, target, buffer_length, length_or_indicator, offset, &consumed);
    if (rc == SQL_ERROR) {
        /* Nothing delivered: the next call starts the column afresh. */
        s->piece_column = 0;
        return rc;
    }
    if (rc == SQL_NO_DATA) return rc;
    s->piece_column = column;
    s->piece_offset = offset + consumed;
    s->piece_done = rc == SQL_SUCCESS;
    return rc;
}

SQLRETURN SQLRowCount(SQLHSTMT stmt, SQLINTEGER *count)
{
    stmt_t *s;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (!s->executed) return fail(&s->h, "HY010", "function sequence error: nothing executed");
    if (count) *count = s->row_count;
    return SQL_SUCCESS;
}

/* A CALL's next result set (T471); SQL_NO_DATA closes the cursor. */
SQLRETURN SQLMoreResults(SQLHSTMT stmt)
{
    stmt_t *s;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (s->s && s->executed && s->cursor && db_next_result(s->s) == DB_OK) {
        s->batch = NULL;
        s->on_row = 0;
        s->piece_column = 0;
        s->row_count = -1;
        return SQL_SUCCESS;
    }
    close_cursor(s);
    return SQL_NO_DATA;
}

SQLRETURN SQLCloseCursor(SQLHSTMT stmt)
{
    stmt_t *s;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (!s->cursor) return fail(&s->h, "24000", "invalid cursor state");
    close_cursor(s);
    return SQL_SUCCESS;
}

SQLRETURN SQLCancel(SQLHSTMT stmt)
{
    stmt_t *s;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (s->s) db_cancel(s->s);
    return SQL_SUCCESS;
}

SQLRETURN SQLSetStmtAttr(SQLHSTMT stmt, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER length)
{
    stmt_t *s;
    (void)length;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (attribute == SQL_ATTR_CURSOR_TYPE)
        return (size_t)value == SQL_CURSOR_FORWARD_ONLY ? SQL_SUCCESS :
               warn(&s->h, "01S02", "option value changed: the cursor is forward-only");
    return fail(&s->h, "HY092", "invalid attribute or option identifier");
}

SQLRETURN SQLGetStmtAttr(SQLHSTMT stmt, SQLINTEGER attribute, SQLPOINTER value, SQLINTEGER buffer_length,
                         SQLINTEGER *length)
{
    stmt_t *s;
    (void)buffer_length;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    if (!value) return fail(&s->h, "HY009", "invalid use of null pointer");
    if (attribute != SQL_ATTR_CURSOR_TYPE) return fail(&s->h, "HY092", "invalid attribute or option identifier");
    *(SQLUINTEGER *)value = SQL_CURSOR_FORWARD_ONLY;
    if (length) *length = (SQLINTEGER)sizeof(SQLUINTEGER);
    return SQL_SUCCESS;
}

/* ------------------------------------------------------------ catalog */

/* Run a catalog query, its text in pieces (C89 literals stay short),
 * whose ? markers take the given patterns ('%' for a NULL argument), as
 * ExecDirect would. */
static SQLRETURN catalog_query(stmt_t *s, const char *const *pieces, const SQLCHAR **args,
                               const SQLSMALLINT *lengths, size_t count)
{
    SQLRETURN rc;
    size_t i, n, total;
    char *sql;
    db_status_t status;
    if (s->cursor) return fail(&s->h, "24000", "invalid cursor state");
    for (i = total = 0; pieces[i]; i++) total += strlen(pieces[i]);
    sql = (char *)malloc(total + 1);
    if (!sql) return fail(&s->h, "HY001", "memory allocation error");
    for (i = total = 0; pieces[i]; i++) {
        memcpy(sql + total, pieces[i], strlen(pieces[i]));
        total += strlen(pieces[i]);
    }
    sql[total] = '\0';
    rc = prepare_text(s, sql, total);
    free(sql);
    if (rc == SQL_ERROR) return rc;
    for (i = 0; i < count; i++) {
        if (!args[i]) status = db_bind_text(s->s, i + 1, "%", 1);
        else {
            if (!text_length(args[i], lengths[i], &n)) return fail(&s->h, "HY090", "invalid string or buffer length");
            status = db_bind_text(s->s, i + 1, (const char *)args[i], n);
        }
        if (status != DB_OK) return engine_error(&s->h, s->dbc->db);
    }
    status = db_execute(s->s);
    if (status != DB_OK) return engine_error(&s->h, s->dbc->db);
    s->executed = 1;
    s->cursor = 1;
    s->batch = NULL;
    s->on_row = 0;
    s->row_count = -1;
    return SQL_SUCCESS;
}

#define TABLE_TYPE "CASE table_type WHEN 'BASE TABLE' THEN 'TABLE' ELSE table_type END"

SQLRETURN SQLTables(SQLHSTMT stmt, SQLCHAR *catalog, SQLSMALLINT catalog_length, SQLCHAR *schema,
                    SQLSMALLINT schema_length, SQLCHAR *table, SQLSMALLINT table_length, SQLCHAR *types,
                    SQLSMALLINT types_length)
{
    stmt_t *s;
    const SQLCHAR *args[3];
    SQLSMALLINT lengths[3];
    char sql[1024], list[512];
    const char *pieces[2];
    size_t n, i, k;
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    args[0] = catalog; lengths[0] = catalog_length;
    args[1] = schema; lengths[1] = schema_length;
    args[2] = table; lengths[2] = table_length;
    /* TABLE_TYPE values, quoted or not, as a list of literals. */
    list[0] = '\0';
    if (types) {
        const char *t;
        if (!text_length(types, types_length, &n)) return fail(&s->h, "HY090", "invalid string or buffer length");
        t = (const char *)types;
        for (i = 0, k = 0; i < n && k + 4 < sizeof(list);) {
            size_t start;
            while (i < n && (t[i] == ',' || t[i] == ' ' || t[i] == '\'')) i++;
            start = i;
            while (i < n && t[i] != ',' && t[i] != '\'') i++;
            if (i == start) continue;
            if (k) list[k++] = ',';
            list[k++] = '\'';
            for (; start < i && k + 3 < sizeof(list); start++)
                if (isalnum((unsigned char)t[start]) || t[start] == ' ' || t[start] == '_')
                    list[k++] = (char)toupper((unsigned char)t[start]);
            while (k && list[k - 1] == ' ') k--;
            list[k++] = '\'';
        }
        list[k] = '\0';
    }
    sprintf(sql, "SELECT table_catalog AS table_cat, table_schema AS table_schem, table_name, "
            TABLE_TYPE " AS table_type, CAST(NULL AS VARCHAR(1)) AS remarks FROM information_schema.tables "
            "WHERE table_catalog LIKE ? AND table_schema LIKE ? AND table_name LIKE ?%s%s%s "
            "ORDER BY 4, 2, 3",
            list[0] ? " AND " TABLE_TYPE " IN (" : "", list, list[0] ? ")" : "");
    pieces[0] = sql;
    pieces[1] = NULL;
    return catalog_query(s, pieces, args, lengths, 3);
}

SQLRETURN SQLColumns(SQLHSTMT stmt, SQLCHAR *catalog, SQLSMALLINT catalog_length, SQLCHAR *schema,
                     SQLSMALLINT schema_length, SQLCHAR *table, SQLSMALLINT table_length, SQLCHAR *column,
                     SQLSMALLINT column_length)
{
    static const char *const columns_sql[] = {
        "SELECT table_catalog AS table_cat, table_schema AS table_schem, table_name, column_name, ",
        "CASE data_type WHEN 'character' THEN 1 WHEN 'numeric' THEN 2 WHEN 'decimal' THEN 3 ",
        "WHEN 'integer' THEN 4 WHEN 'smallint' THEN 5 WHEN 'real' THEN 7 WHEN 'double precision' THEN 8 ",
        "WHEN 'character varying' THEN 12 WHEN 'boolean' THEN 16 WHEN 'bigint' THEN 25 ",
        "WHEN 'binary large object' THEN 30 WHEN 'character large object' THEN 40 WHEN 'binary' THEN 60 ",
        "WHEN 'binary varying' THEN 61 WHEN 'date' THEN 91 WHEN 'time without time zone' THEN 92 ",
        "WHEN 'timestamp without time zone' THEN 93 WHEN 'time with time zone' THEN 94 ",
        "WHEN 'timestamp with time zone' THEN 95 WHEN 'interval' THEN 10 ELSE 0 END AS data_type, ",
        "data_type AS type_name, COALESCE(character_maximum_length, numeric_precision, datetime_precision) ",
        "AS column_size, character_maximum_length AS buffer_length, numeric_scale AS decimal_digits, ",
        "numeric_precision_radix AS num_prec_radix, CASE is_nullable WHEN 'NO' THEN 0 ELSE 1 END AS nullable, ",
        "CAST(NULL AS VARCHAR(1)) AS remarks, column_default AS column_def, ",
        "CASE WHEN data_type LIKE 'date%' OR data_type LIKE 'time%' THEN 9 WHEN data_type = 'interval' THEN 10 ",
        "ELSE NULL END AS sql_data_type, ",
        "CASE data_type WHEN 'date' THEN 1 WHEN 'time without time zone' THEN 2 ",
        "WHEN 'timestamp without time zone' THEN 3 WHEN 'time with time zone' THEN 4 ",
        "WHEN 'timestamp with time zone' THEN 5 ELSE NULL END AS sql_datetime_sub, ",
        "character_maximum_length AS char_octet_length, ",
        "ordinal_position, is_nullable FROM information_schema.columns ",
        "WHERE table_catalog LIKE ? AND table_schema LIKE ? AND table_name LIKE ? AND column_name LIKE ? ",
        "ORDER BY 2, 3, 17",
        NULL
    };
    stmt_t *s;
    const SQLCHAR *args[4];
    SQLSMALLINT lengths[4];
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    args[0] = catalog; lengths[0] = catalog_length;
    args[1] = schema; lengths[1] = schema_length;
    args[2] = table; lengths[2] = table_length;
    args[3] = column; lengths[3] = column_length;
    return catalog_query(s, columns_sql, args, lengths, 4);
}

SQLRETURN SQLPrimaryKeys(SQLHSTMT stmt, SQLCHAR *catalog, SQLSMALLINT catalog_length, SQLCHAR *schema,
                         SQLSMALLINT schema_length, SQLCHAR *table, SQLSMALLINT table_length)
{
    static const char *const keys_sql[] = {
        "SELECT k.table_catalog AS table_cat, k.table_schema AS table_schem, k.table_name, k.column_name, ",
        "k.ordinal_position AS key_seq, k.constraint_name AS pk_name ",
        "FROM information_schema.key_column_usage AS k JOIN information_schema.table_constraints AS c ",
        "ON c.constraint_catalog = k.constraint_catalog AND c.constraint_schema = k.constraint_schema ",
        "AND c.constraint_name = k.constraint_name ",
        "WHERE c.constraint_type = 'PRIMARY KEY' AND k.table_catalog LIKE ? AND k.table_schema LIKE ? ",
        "AND k.table_name LIKE ? ORDER BY 2, 3, 5",
        NULL
    };
    stmt_t *s;
    const SQLCHAR *args[3];
    SQLSMALLINT lengths[3];
    s = as_stmt(stmt);
    if (!s) return SQL_INVALID_HANDLE;
    clear_diags(&s->h);
    args[0] = catalog; lengths[0] = catalog_length;
    args[1] = schema; lengths[1] = schema_length;
    args[2] = table; lengths[2] = table_length;
    return catalog_query(s, keys_sql, args, lengths, 3);
}

/* ------------------------------------------------------------ diagnostics out */

SQLRETURN SQLGetDiagRec(SQLSMALLINT handle_type, SQLHANDLE handle, SQLSMALLINT record, SQLCHAR *sqlstate,
                        SQLINTEGER *native, SQLCHAR *message, SQLSMALLINT buffer_length,
                        SQLSMALLINT *message_length)
{
    handle_t *h;
    const diag_t *d;
    SQLINTEGER n;
    SQLRETURN rc;
    h = as_handle(handle_type, handle);
    if (!h) return SQL_INVALID_HANDLE;
    if (record < 1) return SQL_ERROR;
    if (buffer_length < 0) return SQL_ERROR;
    if (record > h->count) return SQL_NO_DATA;
    d = &h->diags[record - 1];
    if (sqlstate) memcpy(sqlstate, d->sqlstate, 6);
    if (native) *native = d->native;
    rc = SQL_SUCCESS;
    n = (SQLINTEGER)strlen(d->message);
    if (message && buffer_length > 0) {
        size_t copy;
        copy = (size_t)n < (size_t)buffer_length ? (size_t)n : (size_t)buffer_length - 1;
        memcpy(message, d->message, copy);
        message[copy] = '\0';
        if (copy < (size_t)n) rc = SQL_SUCCESS_WITH_INFO;
    }
    if (message_length) *message_length = (SQLSMALLINT)n;
    return rc;
}

SQLRETURN SQLGetDiagField(SQLSMALLINT handle_type, SQLHANDLE handle, SQLSMALLINT record, SQLSMALLINT field,
                          SQLPOINTER value, SQLSMALLINT buffer_length, SQLSMALLINT *length)
{
    handle_t *h;
    const diag_t *d;
    h = as_handle(handle_type, handle);
    if (!h) return SQL_INVALID_HANDLE;
    if (!value) return SQL_ERROR;
    if (record == 0) {
        /* Header fields. */
        if (field == SQL_DIAG_NUMBER) { *(SQLINTEGER *)value = h->count; return SQL_SUCCESS; }
        if (field == SQL_DIAG_ROW_COUNT) {
            if (handle_type != SQL_HANDLE_STMT) return SQL_ERROR;
            *(SQLINTEGER *)value = as_stmt(handle)->row_count;
            return SQL_SUCCESS;
        }
        return SQL_ERROR;
    }
    if (record < 0) return SQL_ERROR;
    if (record > h->count) return SQL_NO_DATA;
    d = &h->diags[record - 1];
    switch (field) {
    case SQL_DIAG_SQLSTATE: case SQL_DIAG_MESSAGE_TEXT:
        {
            const char *text;
            size_t n, copy;
            text = field == SQL_DIAG_SQLSTATE ? d->sqlstate : d->message;
            n = strlen(text);
            if (length) *length = (SQLSMALLINT)n;
            if (buffer_length <= 0) return n ? SQL_SUCCESS_WITH_INFO : SQL_SUCCESS;
            copy = n < (size_t)buffer_length ? n : (size_t)buffer_length - 1;
            memcpy(value, text, copy);
            ((char *)value)[copy] = '\0';
            return copy < n ? SQL_SUCCESS_WITH_INFO : SQL_SUCCESS;
        }
    case SQL_DIAG_NATIVE: *(SQLINTEGER *)value = d->native; return SQL_SUCCESS;
    default: return SQL_ERROR;
    }
}

SQLRETURN SQLError(SQLHENV env, SQLHDBC dbc, SQLHSTMT stmt, SQLCHAR *sqlstate, SQLINTEGER *native,
                   SQLCHAR *message, SQLSMALLINT buffer_length, SQLSMALLINT *message_length)
{
    handle_t *h;
    SQLSMALLINT type;
    SQLHANDLE handle;
    SQLRETURN rc;
    if (stmt) { type = SQL_HANDLE_STMT; handle = stmt; }
    else if (dbc) { type = SQL_HANDLE_DBC; handle = dbc; }
    else { type = SQL_HANDLE_ENV; handle = env; }
    h = as_handle(type, handle);
    if (!h) return SQL_INVALID_HANDLE;
    if (h->next_error >= h->count) return SQL_NO_DATA;
    rc = SQLGetDiagRec(type, handle, (SQLSMALLINT)(h->next_error + 1), sqlstate, native, message,
                       buffer_length, message_length);
    h->next_error++;
    return rc;
}
