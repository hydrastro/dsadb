/* CPython extension for DSA DB: one C call per statement, as Python's
 * sqlite3 module does. The engine stays strict C89; this binding follows
 * CPython's own C dialect and links the shared library.
 *
 *   import dsadb
 *   db = dsadb.connect()                        # in-memory database
 *   db = dsadb.connect(snapshot="x.snap")       # paged, read-only snapshot
 *   db = dsadb.connect(load="x.snap")           # snapshot loaded into memory
 *   db = dsadb.connect(live="dir")              # live directory, read-write
 *   db = dsadb.connect(live="dir", reader=True) # paged, read-only live view
 *   rows = db.execute("SELECT ... WHERE id=?", (7,))   # list of tuples
 *
 * Prepared statements are cached by SQL text. A connection is not
 * thread-safe; the GIL is held while the engine runs. */
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <string.h>
#include "db.h"

#define CACHE_LIMIT 256

static PyObject *DsadbError;
static PyObject *decimal_type, *datetime_type, *date_type, *time_type;

typedef struct {
    PyObject_HEAD
    db_t *db;
    PyObject *cache;               /* str -> capsule holding a db_stmt_t */
    size_t changes;
} Connection;

static PyObject *raise_status(db_t *db, db_status_t status)
{
    const db_error_t *e;
    PyObject *exc, *code;
    e = db ? db_last_error(db) : NULL;
    exc = PyObject_CallFunction(DsadbError, "s",
        e && e->message[0] ? e->message : db_status_name(status));
    if (!exc) return NULL;
    code = PyLong_FromLong((long)status);
    if (code) {
        PyObject_SetAttrString(exc, "code", code);
        Py_DECREF(code);
    }
    code = PyUnicode_FromString(db_status_name(status));
    if (code) {
        PyObject_SetAttrString(exc, "status", code);
        Py_DECREF(code);
    }
    code = PyUnicode_FromString(e && e->code == status && e->sqlstate[0] ? e->sqlstate : db_status_sqlstate(status));
    if (code) {
        PyObject_SetAttrString(exc, "sqlstate", code);
        Py_DECREF(code);
    }
    PyErr_SetObject(DsadbError, exc);
    Py_DECREF(exc);
    return NULL;
}

/* A failure the module finds itself: DB_STATE with its own SQLSTATE. */
static PyObject *raise_module(const char *sqlstate, const char *message)
{
    PyObject *exc, *value;
    exc = PyObject_CallFunction(DsadbError, "s", message);
    if (!exc) return NULL;
    value = PyLong_FromLong((long)DB_STATE);
    if (value) { PyObject_SetAttrString(exc, "code", value); Py_DECREF(value); }
    value = PyUnicode_FromString(db_status_name(DB_STATE));
    if (value) { PyObject_SetAttrString(exc, "status", value); Py_DECREF(value); }
    value = PyUnicode_FromString(sqlstate);
    if (value) { PyObject_SetAttrString(exc, "sqlstate", value); Py_DECREF(value); }
    PyErr_SetObject(DsadbError, exc);
    Py_DECREF(exc);
    return NULL;
}

static void finalize_capsule(PyObject *capsule)
{
    db_stmt_t *stmt;
    stmt = (db_stmt_t *)PyCapsule_GetPointer(capsule, "dsadb.stmt");
    if (stmt) db_finalize(stmt);
}

static void clear_cache(Connection *c)
{
    if (c->cache) PyDict_Clear(c->cache);
}

static int bind_one(db_stmt_t *stmt, size_t i, PyObject *v, db_t *db)
{
    db_status_t status;
    if (v == Py_None) status = db_bind_null(stmt, i);
    else if (PyBool_Check(v)) status = db_bind_boolean(stmt, i, v == Py_True);
    else if (PyLong_Check(v)) {
        int overflow;
        long n;
        n = PyLong_AsLongAndOverflow(v, &overflow);
        if (!overflow && n >= DB_INTEGER_MIN && n <= DB_INTEGER_MAX)
            status = db_bind_integer(stmt, i, n);
        else {
            PyObject *text;
            const char *digits;
            if (overflow == 0 && PyErr_Occurred()) return -1;
            text = PyObject_Str(v);
            if (!text) return -1;
            digits = PyUnicode_AsUTF8(text);
            status = digits ? db_bind_bigint(stmt, i, digits) : DB_ERROR;
            Py_DECREF(text);
            if (!digits) return -1;
        }
    } else if (PyFloat_Check(v)) status = db_bind_double(stmt, i, PyFloat_AS_DOUBLE(v));
    else if (PyUnicode_Check(v)) {
        Py_ssize_t size;
        const char *data;
        data = PyUnicode_AsUTF8AndSize(v, &size);
        if (!data) return -1;
        status = db_bind_text(stmt, i, data, (size_t)size);
    } else if (PyBytes_Check(v))
        status = db_bind_text(stmt, i, PyBytes_AS_STRING(v), (size_t)PyBytes_GET_SIZE(v));
    else if (PyObject_IsInstance(v, decimal_type) == 1) {
        PyObject *text;
        const char *digits;
        text = PyObject_Str(v);
        if (!text) return -1;
        digits = PyUnicode_AsUTF8(text);
        status = digits ? db_bind_decimal(stmt, i, digits) : DB_ERROR;
        Py_DECREF(text);
        if (!digits) return -1;
    } else {
        PyObject *iso;
        const char *spelling;
        int kind;
        kind = PyObject_IsInstance(v, datetime_type) == 1 ? 0 :
               PyObject_IsInstance(v, date_type) == 1 ? 1 :
               PyObject_IsInstance(v, time_type) == 1 ? 2 : -1;
        if (kind < 0) {
            PyErr_Format(PyExc_TypeError, "unsupported parameter type: %s", Py_TYPE(v)->tp_name);
            return -1;
        }
        iso = kind ? PyObject_CallMethod(v, "isoformat", NULL) :
                     PyObject_CallMethod(v, "isoformat", "s", " ");
        if (!iso) return -1;
        spelling = PyUnicode_AsUTF8(iso);
        if (!spelling) { Py_DECREF(iso); return -1; }
        status = kind == 0 ? db_bind_timestamp(stmt, i, spelling) :
                 kind == 1 ? db_bind_date(stmt, i, spelling) : db_bind_time(stmt, i, spelling);
        Py_DECREF(iso);
    }
    if (status != DB_OK) {
        raise_status(db, status);
        return -1;
    }
    return 0;
}

static PyObject *cell(const db_vector_t *v, size_t r)
{
    const db_text_t *t;
    if (!v->valid[r]) Py_RETURN_NONE;
    switch (v->type) {
    case DB_INTEGER: return PyLong_FromLong(v->integers[r]);
    case DB_BOOLEAN: return PyBool_FromLong(v->integers[r]);
    case DB_TEXT:
        t = &v->texts[r];
        return PyUnicode_DecodeUTF8(t->data, (Py_ssize_t)t->size, "surrogateescape");
    case DB_BIGINT:
        return PyLong_FromString(v->texts[r].data, NULL, 10);
    case DB_DECIMAL:
        return PyObject_CallFunction(decimal_type, "s", v->texts[r].data);
    case DB_DOUBLE:
        return PyFloat_FromDouble(PyOS_string_to_double(v->texts[r].data, NULL, NULL));
    default:
        t = &v->texts[r];
        return PyUnicode_DecodeUTF8(t->data, (Py_ssize_t)t->size, "strict");
    }
}

static db_stmt_t *statement(Connection *c, PyObject *sql)
{
    PyObject *capsule;
    db_stmt_t *stmt;
    const char *text;
    db_status_t status;
    capsule = PyDict_GetItemWithError(c->cache, sql);
    if (capsule) return (db_stmt_t *)PyCapsule_GetPointer(capsule, "dsadb.stmt");
    if (PyErr_Occurred()) return NULL;
    text = PyUnicode_AsUTF8(sql);
    if (!text) return NULL;
    status = db_prepare(c->db, text, &stmt);
    if (status != DB_OK) { raise_status(c->db, status); return NULL; }
    capsule = PyCapsule_New(stmt, "dsadb.stmt", finalize_capsule);
    if (!capsule) { db_finalize(stmt); return NULL; }
    if (PyDict_GET_SIZE(c->cache) >= CACHE_LIMIT) clear_cache(c);
    if (PyDict_SetItem(c->cache, sql, capsule) < 0) { Py_DECREF(capsule); return NULL; }
    Py_DECREF(capsule);
    return stmt;
}

static int check_open(Connection *c)
{
    if (c->db) return 0;
    raise_module("08003", "the connection is closed");
    return -1;
}

/* A schema change since the statement was prepared: prepare it again. */
static int stale(db_t *db, db_status_t status)
{
    const db_error_t *e;
    if (status != DB_STATE) return 0;
    e = db_last_error(db);
    return e && strstr(e->message, "prepare again") != NULL;
}

/* Bind, execute and collect every row as a tuple. With retry, a stale
 * statement sets *retry and returns NULL without raising. */
static PyObject *run(Connection *c, db_stmt_t *stmt, PyObject *params, int collect, int *retry)
{
    const db_batch_t *batch;
    PyObject *rows, *row, *value;
    db_status_t status;
    size_t i, n, r, k;
    n = db_parameter_count(stmt);
    if (params && params != Py_None) {
        PyObject *seq;
        seq = PySequence_Fast(params, "parameters must be a sequence");
        if (!seq) return NULL;
        if ((size_t)PySequence_Fast_GET_SIZE(seq) != n) {
            char message[96];
            sprintf(message, "expected %lu parameters, got %ld", (unsigned long)n,
                    (long)PySequence_Fast_GET_SIZE(seq));
            raise_module("07001", message);
            Py_DECREF(seq);
            return NULL;
        }
        for (i = 0; i < n; i++)
            if (bind_one(stmt, i + 1, PySequence_Fast_GET_ITEM(seq, i), c->db) < 0) {
                Py_DECREF(seq);
                return NULL;
            }
        Py_DECREF(seq);
    } else if (n) {
        char message[64];
        sprintf(message, "expected %lu parameters, got 0", (unsigned long)n);
        raise_module("07001", message);
        return NULL;
    }
    status = db_execute(stmt);
    if (status != DB_OK) {
        db_reset(stmt);
        if (retry && stale(c->db, status)) { *retry = 1; return NULL; }
        return raise_status(c->db, status);
    }
    c->changes = db_changes(stmt);
    rows = collect ? PyList_New(0) : NULL;
    if (collect && !rows) return NULL;
    while ((status = db_next(stmt, &batch)) == DB_ROW) {
        if (!collect) continue;
        for (r = 0; r < batch->row_count; r++) {
            row = PyTuple_New((Py_ssize_t)batch->column_count);
            if (!row) goto failed;
            for (k = 0; k < batch->column_count; k++) {
                value = cell(&batch->columns[k], r);
                if (!value) { Py_DECREF(row); goto failed; }
                PyTuple_SET_ITEM(row, (Py_ssize_t)k, value);
            }
            if (PyList_Append(rows, row) < 0) { Py_DECREF(row); goto failed; }
            Py_DECREF(row);
        }
    }
    if (status != DB_DONE) {
        Py_XDECREF(rows);
        db_reset(stmt);
        return raise_status(c->db, status);
    }
    if (!collect) Py_RETURN_NONE;
    return rows;
failed:
    Py_DECREF(rows);
    db_reset(stmt);
    return NULL;
}

/* Run a cached statement, preparing it again once if it went stale. */
static PyObject *run_cached(Connection *c, PyObject *sql, PyObject *params, int collect)
{
    db_stmt_t *stmt;
    PyObject *result;
    int retry;
    stmt = statement(c, sql);
    if (!stmt) return NULL;
    retry = 0;
    result = run(c, stmt, params, collect, &retry);
    if (!retry) return result;
    if (PyDict_DelItem(c->cache, sql) < 0) return NULL;
    stmt = statement(c, sql);
    return stmt ? run(c, stmt, params, collect, NULL) : NULL;
}

static PyObject *Connection_execute(Connection *c, PyObject *args)
{
    PyObject *sql, *params;
    params = NULL;
    if (!PyArg_ParseTuple(args, "U|O:execute", &sql, &params)) return NULL;
    if (check_open(c) < 0) return NULL;
    return run_cached(c, sql, params, 1);
}

static PyObject *Connection_executemany(Connection *c, PyObject *args)
{
    PyObject *sql, *seq, *it, *params, *result;
    size_t total;
    if (!PyArg_ParseTuple(args, "UO:executemany", &sql, &seq)) return NULL;
    if (check_open(c) < 0) return NULL;
    it = PyObject_GetIter(seq);
    if (!it) return NULL;
    total = 0;
    while ((params = PyIter_Next(it)) != NULL) {
        result = run_cached(c, sql, params, 0);
        Py_DECREF(params);
        if (!result) { Py_DECREF(it); return NULL; }
        Py_DECREF(result);
        total += c->changes;
    }
    Py_DECREF(it);
    if (PyErr_Occurred()) return NULL;
    c->changes = total;
    Py_RETURN_NONE;
}

static PyObject *Connection_close(Connection *c, PyObject *unused)
{
    db_status_t status;
    (void)unused;
    if (!c->db) Py_RETURN_NONE;
    clear_cache(c);
    status = db_close(c->db);
    if (status != DB_OK) return raise_status(c->db, status);
    c->db = NULL;
    Py_RETURN_NONE;
}

static PyObject *Connection_enter(Connection *c, PyObject *unused)
{
    (void)unused;
    Py_INCREF(c);
    return (PyObject *)c;
}

static PyObject *Connection_exit(Connection *c, PyObject *args)
{
    PyObject *result;
    (void)args;
    result = Connection_close(c, NULL);
    if (!result) return NULL;
    Py_DECREF(result);
    Py_RETURN_FALSE;
}

static PyObject *Connection_set_clock(Connection *c, PyObject *args)
{
    const char *ts;
    db_status_t status;
    ts = NULL;
    if (!PyArg_ParseTuple(args, "z:set_clock", &ts)) return NULL;
    if (check_open(c) < 0) return NULL;
    status = db_set_clock(c->db, ts);
    if (status != DB_OK) return raise_status(c->db, status);
    Py_RETURN_NONE;
}

static PyObject *Connection_get_changes(Connection *c, void *closure)
{
    (void)closure;
    return PyLong_FromSize_t(c->changes);
}

static PyObject *Connection_get_in_transaction(Connection *c, void *closure)
{
    (void)closure;
    if (check_open(c) < 0) return NULL;
    return PyBool_FromLong(db_in_transaction(c->db));
}

static void Connection_dealloc(Connection *c)
{
    Py_CLEAR(c->cache);
    if (c->db) db_close(c->db);
    Py_TYPE(c)->tp_free((PyObject *)c);
}

static PyMethodDef Connection_methods[] = {
    {"execute", (PyCFunction)Connection_execute, METH_VARARGS,
     "execute(sql, params=()) -> list of tuples"},
    {"executemany", (PyCFunction)Connection_executemany, METH_VARARGS,
     "executemany(sql, sequence_of_params)"},
    {"close", (PyCFunction)Connection_close, METH_NOARGS, "Finalize statements and close."},
    {"set_clock", (PyCFunction)Connection_set_clock, METH_VARARGS,
     "set_clock('YYYY-MM-DD HH:MM:SS[.ffffff]' or None)"},
    {"__enter__", (PyCFunction)Connection_enter, METH_NOARGS, NULL},
    {"__exit__", (PyCFunction)Connection_exit, METH_VARARGS, NULL},
    {NULL, NULL, 0, NULL}
};

static PyGetSetDef Connection_getset[] = {
    {"changes", (getter)Connection_get_changes, NULL, "Rows changed by the last execute(many).", NULL},
    {"in_transaction", (getter)Connection_get_in_transaction, NULL, "An explicit transaction is open.", NULL},
    {NULL, NULL, NULL, NULL, NULL}
};

static PyTypeObject ConnectionType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "dsadb.Connection",
    sizeof(Connection),
};

static PyObject *dsadb_connect(PyObject *self, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"snapshot", "load", "live", "reader", "memory_limit", "sort_memory", NULL};
    const char *snapshot, *load, *live;
    int reader;
    Py_ssize_t memory_limit, sort_memory;
    db_config_t config;
    db_status_t status;
    db_t *db;
    Connection *c;
    (void)self;
    snapshot = load = live = NULL;
    reader = 0;
    memory_limit = sort_memory = -1;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|$zzzpnn:connect", names, &snapshot, &load,
                                     &live, &reader, &memory_limit, &sort_memory))
        return NULL;
    if ((snapshot != NULL) + (load != NULL) + (live != NULL) > 1) {
        PyErr_SetString(PyExc_ValueError, "choose one of snapshot, load and live");
        return NULL;
    }
    if (reader && !live) {
        PyErr_SetString(PyExc_ValueError, "reader applies to live directories");
        return NULL;
    }
    db_config_init(&config);
    if (memory_limit >= 0) config.memory_limit = (size_t)memory_limit;
    db = NULL;
    if (snapshot) status = db_open_snapshot_reader(&config, snapshot, &db);
    else if (load) status = db_open_snapshot(&config, load, &db);
    else if (live) status = reader ? db_open_live_reader(&config, live, &db) : db_open_live(&config, live, &db);
    else status = db_open(&config, &db);
    if (status != DB_OK) {
        const char *path;
        path = snapshot ? snapshot : load ? load : live;
        if (db && db_last_error(db)->message[0]) raise_status(db, status);
        else if (path) {
            PyObject *exc, *code;
            exc = PyObject_CallFunction(DsadbError, "s", "");
            if (exc) {
                PyObject *message;
                message = PyUnicode_FromFormat("cannot open %s: %s", path, db_status_name(status));
                if (message) {
                    PyObject *args;
                    args = PyTuple_Pack(1, message);
                    if (args) { PyObject_SetAttrString(exc, "args", args); Py_DECREF(args); }
                    Py_DECREF(message);
                }
                code = PyLong_FromLong((long)status);
                if (code) { PyObject_SetAttrString(exc, "code", code); Py_DECREF(code); }
                code = PyUnicode_FromString(db_status_name(status));
                if (code) { PyObject_SetAttrString(exc, "status", code); Py_DECREF(code); }
                code = PyUnicode_FromString(db_status_sqlstate(status));
                if (code) { PyObject_SetAttrString(exc, "sqlstate", code); Py_DECREF(code); }
                PyErr_SetObject(DsadbError, exc);
                Py_DECREF(exc);
            }
        } else raise_status(NULL, status);
        if (db) db_close(db);
        return NULL;
    }
    if (sort_memory >= 0) db_set_sort_memory(db, (size_t)sort_memory);
    c = PyObject_New(Connection, &ConnectionType);
    if (!c) { db_close(db); return NULL; }
    c->db = db;
    c->changes = 0;
    c->cache = PyDict_New();
    if (!c->cache) { Py_DECREF(c); return NULL; }
    return (PyObject *)c;
}

static PyMethodDef module_methods[] = {
    {"connect", (PyCFunction)(void (*)(void))dsadb_connect, METH_VARARGS | METH_KEYWORDS,
     "connect(*, snapshot=None, load=None, live=None, reader=False, memory_limit=None, sort_memory=None)"},
    {NULL, NULL, 0, NULL}
};

static struct PyModuleDef module = {
    PyModuleDef_HEAD_INIT, "dsadb", "DSA DB embedded SQL engine.", -1, module_methods,
    NULL, NULL, NULL, NULL
};

PyMODINIT_FUNC PyInit_dsadb(void)
{
    PyObject *m, *decimal;
    ConnectionType.tp_dealloc = (destructor)Connection_dealloc;
    ConnectionType.tp_flags = Py_TPFLAGS_DEFAULT;
    ConnectionType.tp_doc = "A DSA DB connection.";
    ConnectionType.tp_methods = Connection_methods;
    ConnectionType.tp_getset = Connection_getset;
    if (PyType_Ready(&ConnectionType) < 0) return NULL;
    m = PyModule_Create(&module);
    if (!m) return NULL;
    decimal = PyImport_ImportModule("decimal");
    if (!decimal) { Py_DECREF(m); return NULL; }
    decimal_type = PyObject_GetAttrString(decimal, "Decimal");
    Py_DECREF(decimal);
    if (!decimal_type) { Py_DECREF(m); return NULL; }
    decimal = PyImport_ImportModule("datetime");
    if (!decimal) { Py_DECREF(m); return NULL; }
    datetime_type = PyObject_GetAttrString(decimal, "datetime");
    date_type = PyObject_GetAttrString(decimal, "date");
    time_type = PyObject_GetAttrString(decimal, "time");
    Py_DECREF(decimal);
    if (!datetime_type || !date_type || !time_type) { Py_DECREF(m); return NULL; }
    DsadbError = PyErr_NewException("dsadb.Error", NULL, NULL);
    if (!DsadbError) { Py_DECREF(m); return NULL; }
    Py_INCREF(DsadbError);
    if (PyModule_AddObject(m, "Error", DsadbError) < 0) { Py_DECREF(m); return NULL; }
    Py_INCREF(&ConnectionType);
    if (PyModule_AddObject(m, "Connection", (PyObject *)&ConnectionType) < 0) { Py_DECREF(m); return NULL; }
    if (PyModule_AddStringConstant(m, "version", DB_VERSION) < 0) { Py_DECREF(m); return NULL; }
    return m;
}
