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
#include <time.h>
#include "db.h"

#define CACHE_LIMIT 256

static PyObject *DsadbError;
static PyObject *decimal_type, *datetime_type, *date_type, *time_type, *counter_type;

typedef struct {
    PyObject_HEAD
    db_t *db;
    PyObject *cache;               /* str -> capsule holding a db_stmt_t */
    size_t changes;
    double timeout;                /* seconds per statement; 0: none */
    struct timespec deadline;
    int timed_out;
    int armed;                     /* executemany: one deadline for the call */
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

/* The element type a Python value binds as, or -1. */
static int element_kind(PyObject *v)
{
    if (PyBool_Check(v)) return DB_BOOLEAN;
    if (PyLong_Check(v)) {
        int overflow;
        long n;
        n = PyLong_AsLongAndOverflow(v, &overflow);
        if (overflow == 0 && n == -1 && PyErr_Occurred()) PyErr_Clear();
        return !overflow && n >= DB_INTEGER_MIN && n <= DB_INTEGER_MAX ? DB_INTEGER : DB_BIGINT;
    }
    if (PyFloat_Check(v)) return DB_DOUBLE;
    if (PyUnicode_Check(v)) return DB_TEXT;
    if (PyBytes_Check(v) || PyByteArray_Check(v)) return DB_BINARY;
    if (PyObject_IsInstance(v, decimal_type) == 1) return DB_DECIMAL;
    if (PyObject_IsInstance(v, datetime_type) == 1) return DB_TIMESTAMP;
    if (PyObject_IsInstance(v, date_type) == 1) return DB_DATE;
    if (PyObject_IsInstance(v, time_type) == 1) return DB_TIME;
    return -1;
}

/* A list binds as an array of the one type its elements share (INTEGER
 * widening to BIGINT, DECIMAL or DOUBLE), each given as a vector would be. */
/* A list binds as an array; base DB_MULTISET binds a Counter's elements. */
static int bind_list(db_stmt_t *stmt, size_t i, PyObject *list, db_t *db, int base)
{
    Py_ssize_t n, k;
    PyObject **keep;
    unsigned char *valid;
    long *integers;
    db_text_t *texts;
    db_vector_t vector;
    db_status_t status;
    int type, kind;
    n = PyList_GET_SIZE(list);
    type = DB_NULL;
    for (k = 0; k < n; k++) {
        PyObject *item;
        item = PyList_GET_ITEM(list, k);
        if (item == Py_None) continue;
        kind = element_kind(item);
        if (kind < 0 || PyList_Check(item)) {
            PyErr_Format(PyExc_TypeError, "unsupported array element type: %s", Py_TYPE(item)->tp_name);
            return -1;
        }
        if (type == DB_NULL || type == kind) type = kind;
        else if ((type == DB_INTEGER || type == DB_BIGINT || type == DB_DECIMAL || type == DB_DOUBLE) &&
                 (kind == DB_INTEGER || kind == DB_BIGINT || kind == DB_DECIMAL || kind == DB_DOUBLE))
            type = type == DB_DOUBLE || kind == DB_DOUBLE ? DB_DOUBLE :
                   type == DB_DECIMAL || kind == DB_DECIMAL ? DB_DECIMAL : DB_BIGINT;
        else {
            PyErr_SetString(PyExc_TypeError, "array elements must share one type");
            return -1;
        }
    }
    valid = (unsigned char *)PyMem_Malloc((size_t)n + 1);
    integers = (long *)PyMem_Malloc(((size_t)n + 1) * sizeof(long));
    texts = (db_text_t *)PyMem_Malloc(((size_t)n + 1) * sizeof(db_text_t));
    keep = (PyObject **)PyMem_Calloc((size_t)n + 1, sizeof(PyObject *));
    if (!valid || !integers || !texts || !keep) {
        PyMem_Free(valid); PyMem_Free(integers); PyMem_Free(texts); PyMem_Free(keep);
        PyErr_NoMemory();
        return -1;
    }
    status = DB_OK;
    for (k = 0; k < n; k++) {
        PyObject *item, *text;
        Py_ssize_t size;
        const char *data;
        item = PyList_GET_ITEM(list, k);
        valid[k] = item != Py_None;
        integers[k] = 0;
        texts[k].data = "";
        texts[k].size = 0;
        if (item == Py_None) continue;
        if (type == DB_INTEGER || type == DB_BOOLEAN) { integers[k] = PyLong_AsLong(item); continue; }
        if (type == DB_BINARY) {
            texts[k].data = PyBytes_Check(item) ? PyBytes_AS_STRING(item) : PyByteArray_AS_STRING(item);
            texts[k].size = (size_t)(PyBytes_Check(item) ? PyBytes_GET_SIZE(item) : PyByteArray_GET_SIZE(item));
            continue;
        }
        if (type == DB_TEXT) { text = item; Py_INCREF(text); }
        else if (type == DB_DOUBLE) {
            PyObject *real;
            real = PyNumber_Float(item);
            text = real ? PyObject_Repr(real) : NULL;
            Py_XDECREF(real);
        }
        else if (type == DB_TIMESTAMP) text = PyObject_CallMethod(item, "isoformat", "s", " ");
        else if (type == DB_DATE || type == DB_TIME) text = PyObject_CallMethod(item, "isoformat", NULL);
        else text = PyObject_Str(item);
        if (!text) { status = DB_ERROR; break; }
        keep[k] = text;
        data = PyUnicode_AsUTF8AndSize(text, &size);
        if (!data) { status = DB_ERROR; break; }
        texts[k].data = data;
        texts[k].size = (size_t)size;
    }
    if (status == DB_OK) {
        vector.type = (db_type_t)type;
        vector.valid = valid;
        vector.integers = integers;
        vector.texts = texts;
        vector.reals = NULL;
        status = db_bind_collection(stmt, i, (db_type_t)(base + type), &vector, (size_t)n);
        if (status != DB_OK) raise_status(db, status);
    }
    for (k = 0; k < n; k++) Py_XDECREF(keep[k]);
    PyMem_Free(valid); PyMem_Free(integers); PyMem_Free(texts); PyMem_Free(keep);
    return status == DB_OK ? 0 : -1;
}

static int bind_one(db_stmt_t *stmt, size_t i, PyObject *v, db_t *db)
{
    db_status_t status;
    /* Scalars first: the collection checks below cost more. */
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
        status = db_bind_blob(stmt, i, PyBytes_AS_STRING(v), (size_t)PyBytes_GET_SIZE(v));
    else if (PyByteArray_Check(v))
        status = db_bind_blob(stmt, i, PyByteArray_AS_STRING(v), (size_t)PyByteArray_GET_SIZE(v));
    else if (PyMemoryView_Check(v)) {
        /* Any buffer of bytes: a binary string. */
        Py_buffer view;
        if (PyObject_GetBuffer(v, &view, PyBUF_SIMPLE) < 0) return -1;
        status = db_bind_blob(stmt, i, view.buf, (size_t)view.len);
        PyBuffer_Release(&view);
    }
    else if (PyList_Check(v)) return bind_list(stmt, i, v, db, DB_ARRAY);
    else if (PyObject_IsInstance(v, counter_type) == 1) {
        /* collections.Counter: a multiset, each element as often as counted. */
        PyObject *elements, *list;
        int result;
        elements = PyObject_CallMethod(v, "elements", NULL);
        list = elements ? PySequence_List(elements) : NULL;
        Py_XDECREF(elements);
        if (!list) return -1;
        result = bind_list(stmt, i, list, db, DB_MULTISET);
        Py_DECREF(list);
        return result;
    }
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

static PyObject *cell(const db_vector_t *v, size_t r);

/* An array or multiset: a list of its elements, each converted as a
 * one-row vector of the element type would be. */
static PyObject *collection_cell(db_type_t type, const db_text_t *view)
{
    PyObject *list, *item;
    db_vector_t element;
    db_text_t text;
    char buffer[DB_ELEMENT_BUFFER];
    unsigned char valid;
    size_t offset;
    long integer;
    int ok;
    list = PyList_New(0);
    if (!list) return NULL;
    element.type = (db_type_t)(type & 31);
    element.valid = &valid;
    element.integers = &integer;
    element.texts = &text;
    element.reals = NULL;
    offset = 0;
    while (db_collection_next(view, element.type, &offset, &ok, &integer, &text, buffer)) {
        valid = (unsigned char)ok;
        item = cell(&element, 0);
        if (!item || PyList_Append(list, item) < 0) {
            Py_XDECREF(item);
            Py_DECREF(list);
            return NULL;
        }
        Py_DECREF(item);
    }
    return list;
}

static PyObject *cell(const db_vector_t *v, size_t r)
{
    const db_text_t *t;
    if (!v->valid[r]) Py_RETURN_NONE;
    if (v->type >= DB_ARRAY) return collection_cell(v->type, &v->texts[r]);
    switch (v->type) {
    case DB_INTEGER: return PyLong_FromLong(v->integers[r]);
    case DB_BOOLEAN: return PyBool_FromLong(v->integers[r]);
    case DB_TEXT:
        t = &v->texts[r];
        return PyUnicode_DecodeUTF8(t->data, (Py_ssize_t)t->size, "surrogateescape");
    case DB_BINARY:
        t = &v->texts[r];
        return PyBytes_FromStringAndSize(t->data, (Py_ssize_t)t->size);
    case DB_BIGINT:
        return PyLong_FromString(v->texts[r].data, NULL, 10);
    case DB_DECIMAL:
        return PyObject_CallFunction(decimal_type, "s", v->texts[r].data);
    case DB_DOUBLE:
        if (v->reals) return PyFloat_FromDouble(v->reals[r]);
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
    db_raw_doubles(stmt, 1);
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

/* The progress handler of a connection with a timeout. */
static int past_deadline(void *user)
{
    Connection *c;
    struct timespec now;
    c = (Connection *)user;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    if (now.tv_sec < c->deadline.tv_sec ||
        (now.tv_sec == c->deadline.tv_sec && now.tv_nsec < c->deadline.tv_nsec)) return 0;
    c->timed_out = 1;
    return 1;
}

/* Start the clock of one statement. */
static void arm_timeout(Connection *c)
{
    double whole;
    long nanoseconds;
    c->timed_out = 0;
    if (c->timeout <= 0 || clock_gettime(CLOCK_MONOTONIC, &c->deadline) != 0) return;
    whole = (double)(long)c->timeout;
    nanoseconds = c->deadline.tv_nsec + (long)((c->timeout - whole) * 1e9);
    c->deadline.tv_sec += (time_t)whole + nanoseconds / 1000000000L;
    c->deadline.tv_nsec = nanoseconds % 1000000000L;
}

static PyObject *raise_failure(Connection *c, db_status_t status)
{
    if (status == DB_CANCELLED && c->timed_out) {
        PyObject *exc, *value;
        char message[96];
        sprintf(message, "statement timed out after %g seconds", c->timeout);
        exc = PyObject_CallFunction(DsadbError, "s", message);
        if (!exc) return NULL;
        value = PyLong_FromLong((long)DB_CANCELLED);
        if (value) { PyObject_SetAttrString(exc, "code", value); Py_DECREF(value); }
        value = PyUnicode_FromString(db_status_name(DB_CANCELLED));
        if (value) { PyObject_SetAttrString(exc, "status", value); Py_DECREF(value); }
        value = PyUnicode_FromString("57014");
        if (value) { PyObject_SetAttrString(exc, "sqlstate", value); Py_DECREF(value); }
        PyErr_SetObject(DsadbError, exc);
        Py_DECREF(exc);
        return NULL;
    }
    return raise_status(c->db, status);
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
        if ((size_t)PySequence_Fast_GET_SIZE(seq) != n && retry) {
            /* A cached EXECUTE may name a statement prepared again since:
             * prepare it again before counting. */
            Py_DECREF(seq);
            *retry = 1;
            return NULL;
        }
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
    } else if (n && retry) {
        *retry = 1;
        return NULL;
    } else if (n) {
        char message[64];
        sprintf(message, "expected %lu parameters, got 0", (unsigned long)n);
        raise_module("07001", message);
        return NULL;
    }
    if (!c->armed) arm_timeout(c);
    status = db_execute(stmt);
    if (status != DB_OK) {
        db_reset(stmt);
        if (retry && stale(c->db, status)) { *retry = 1; return NULL; }
        return raise_failure(c, status);
    }
    c->changes = db_changes(stmt);
    if (collect == 2) {
        /* Every result: a CALL's OUT parameters' row, then its result sets. */
        PyObject *all, *one;
        all = PyList_New(0);
        if (!all) { db_reset(stmt); return NULL; }
        do {
            if (!db_column_count(stmt)) continue;
            one = PyList_New(0);
            if (!one || PyList_Append(all, one) < 0) {
                Py_XDECREF(one);
                Py_DECREF(all);
                db_reset(stmt);
                return NULL;
            }
            Py_DECREF(one);
            while ((status = db_next(stmt, &batch)) == DB_ROW) {
                for (r = 0; r < batch->row_count; r++) {
                    row = PyTuple_New((Py_ssize_t)batch->column_count);
                    if (!row) { Py_DECREF(all); db_reset(stmt); return NULL; }
                    for (k = 0; k < batch->column_count; k++) {
                        value = cell(&batch->columns[k], r);
                        if (!value) { Py_DECREF(row); Py_DECREF(all); db_reset(stmt); return NULL; }
                        PyTuple_SET_ITEM(row, (Py_ssize_t)k, value);
                    }
                    if (PyList_Append(one, row) < 0) { Py_DECREF(row); Py_DECREF(all); db_reset(stmt); return NULL; }
                    Py_DECREF(row);
                }
            }
            if (status != DB_DONE) {
                Py_DECREF(all);
                db_reset(stmt);
                return raise_failure(c, status);
            }
        } while (db_next_result(stmt) == DB_OK);
        db_reset(stmt);
        return all;
    }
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
        return raise_failure(c, status);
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

static PyObject *Connection_results(Connection *c, PyObject *args)
{
    PyObject *sql, *params;
    params = NULL;
    if (!PyArg_ParseTuple(args, "U|O:results", &sql, &params)) return NULL;
    if (check_open(c) < 0) return NULL;
    return run_cached(c, sql, params, 2);
}

static PyObject *Connection_executemany(Connection *c, PyObject *args)
{
    PyObject *sql, *seq, *it, *params, *result, *capsule;
    db_stmt_t *stmt;
    size_t total;
    int retry;
    if (!PyArg_ParseTuple(args, "UO:executemany", &sql, &seq)) return NULL;
    if (check_open(c) < 0) return NULL;
    it = PyObject_GetIter(seq);
    if (!it) return NULL;
    total = 0;
    capsule = NULL;
    stmt = NULL;
    /* The timeout bounds the whole call, as one deadline: reading the
     * clock once per row would cost more than a small INSERT. */
    arm_timeout(c);
    c->armed = 1;
    while ((params = PyIter_Next(it)) != NULL) {
        /* The statement looked up once, and held (the iterator may run
         * other statements that evict it from the cache); prepared again
         * by run_cached only when a run finds it stale. */
        if (!capsule) {
            stmt = statement(c, sql);
            capsule = stmt ? PyDict_GetItemWithError(c->cache, sql) : NULL;
            if (!capsule) { c->armed = 0; Py_DECREF(params); Py_DECREF(it); return NULL; }
            Py_INCREF(capsule);
        }
        retry = 0;
        result = run(c, stmt, params, 0, &retry);
        if (!result && retry) {
            Py_CLEAR(capsule);
            result = run_cached(c, sql, params, 0);
        }
        Py_DECREF(params);
        if (!result) { c->armed = 0; Py_XDECREF(capsule); Py_DECREF(it); return NULL; }
        Py_DECREF(result);
        total += c->changes;
    }
    c->armed = 0;
    Py_XDECREF(capsule);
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
    if (status == DB_BUSY || status == DB_ERROR) return raise_status(c->db, status);
    c->db = NULL;
    if (status != DB_OK)
        return raise_module(db_status_sqlstate(status),
                            "closed, but the log sync of commits made with synchronous_commit off failed");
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

/* save(path): write a snapshot of the database (db_save_snapshot). */
static PyObject *Connection_save(Connection *c, PyObject *args)
{
    PyObject *path;
    db_status_t status;
    if (!PyArg_ParseTuple(args, "O&:save", PyUnicode_FSConverter, &path)) return NULL;
    if (check_open(c) < 0) { Py_DECREF(path); return NULL; }
    clear_cache(c);
    status = db_save_snapshot(c->db, PyBytes_AS_STRING(path));
    Py_DECREF(path);
    if (status != DB_OK) return raise_status(c->db, status);
    Py_RETURN_NONE;
}

static db_status_t dump_piece(void *user, const char *text, size_t size)
{
    PyObject *list, *piece;
    int failed;
    list = (PyObject *)user;
    piece = PyUnicode_DecodeUTF8(text, (Py_ssize_t)size, "surrogateescape");
    if (!piece) return DB_NOMEM;
    failed = PyList_Append(list, piece) < 0;
    Py_DECREF(piece);
    return failed ? DB_NOMEM : DB_OK;
}

/* dump(): the database as SQL that makes it again. */
static PyObject *Connection_dump(Connection *c, PyObject *unused)
{
    PyObject *list, *empty, *text;
    db_status_t status;
    (void)unused;
    if (check_open(c) < 0) return NULL;
    list = PyList_New(0);
    if (!list) return NULL;
    status = db_dump(c->db, dump_piece, list);
    if (status != DB_OK) {
        Py_DECREF(list);
        if (PyErr_Occurred()) return NULL;
        return raise_status(c->db, status);
    }
    empty = PyUnicode_FromString("");
    text = empty ? PyUnicode_Join(empty, list) : NULL;
    Py_XDECREF(empty);
    Py_DECREF(list);
    return text;
}

/* integrity_check(): raise unless every table and index is consistent. */
static PyObject *Connection_integrity_check(Connection *c, PyObject *unused)
{
    db_status_t status;
    (void)unused;
    if (check_open(c) < 0) return NULL;
    status = db_integrity_check(c->db);
    if (status != DB_OK) return raise_status(c->db, status);
    Py_RETURN_NONE;
}

static PyObject *Connection_get_changes(Connection *c, void *closure)
{
    (void)closure;
    return PyLong_FromSize_t(c->changes);
}

static PyObject *Connection_get_timeout(Connection *c, void *closure)
{
    (void)closure;
    if (c->timeout <= 0) Py_RETURN_NONE;
    return PyFloat_FromDouble(c->timeout);
}

/* timeout = seconds (or None): a statement running longer is cancelled
 * with CANCELLED, SQLSTATE 57014, like PostgreSQL's statement_timeout. */
static int set_timeout(Connection *c, PyObject *value)
{
    double seconds;
    seconds = 0;
    if (value && value != Py_None) {
        seconds = PyFloat_AsDouble(value);
        if (seconds == -1 && PyErr_Occurred()) return -1;
        if (!(seconds >= 0) || seconds > 1e9) {
            PyErr_SetString(PyExc_ValueError, "timeout must be None or from 0 to 1e9 seconds");
            return -1;
        }
    }
    c->timeout = seconds;
    if (c->db) db_set_progress_handler(c->db, seconds > 0 ? 128 : 0, seconds > 0 ? past_deadline : NULL, c);
    return 0;
}

static int Connection_set_timeout(Connection *c, PyObject *value, void *closure)
{
    (void)closure;
    if (!value) {
        PyErr_SetString(PyExc_AttributeError, "timeout cannot be deleted; set None");
        return -1;
    }
    if (check_open(c) < 0) return -1;
    return set_timeout(c, value);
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
    {"results", (PyCFunction)Connection_results, METH_VARARGS,
     "Run one statement and return each of its results as a list of rows: a CALL's OUT parameters' "
     "row first, if it has OUT parameters, then the result sets its procedure returns."},
    {"executemany", (PyCFunction)Connection_executemany, METH_VARARGS,
     "executemany(sql, sequence_of_params)"},
    {"close", (PyCFunction)Connection_close, METH_NOARGS, "Finalize statements and close."},
    {"save", (PyCFunction)Connection_save, METH_VARARGS, "Write a snapshot file of the database."},
    {"dump", (PyCFunction)Connection_dump, METH_NOARGS, "The database as SQL that makes it again."},
    {"integrity_check", (PyCFunction)Connection_integrity_check, METH_NOARGS,
     "Raise unless the stored rows, keys and indexes are consistent."},
    {"set_clock", (PyCFunction)Connection_set_clock, METH_VARARGS,
     "set_clock('YYYY-MM-DD HH:MM:SS[.ffffff]' or None)"},
    {"__enter__", (PyCFunction)Connection_enter, METH_NOARGS, NULL},
    {"__exit__", (PyCFunction)Connection_exit, METH_VARARGS, NULL},
    {NULL, NULL, 0, NULL}
};

static PyGetSetDef Connection_getset[] = {
    {"changes", (getter)Connection_get_changes, NULL, "Rows changed by the last execute(many).", NULL},
    {"in_transaction", (getter)Connection_get_in_transaction, NULL, "An explicit transaction is open.", NULL},
    {"timeout", (getter)Connection_get_timeout, (setter)Connection_set_timeout,
     "Seconds a statement may run before it is cancelled (None: no limit).", NULL},
    {NULL, NULL, NULL, NULL, NULL}
};

static PyTypeObject ConnectionType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "dsadb.Connection",
    sizeof(Connection),
};

static PyObject *dsadb_connect(PyObject *self, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"snapshot", "load", "live", "reader", "memory_limit", "sort_memory", "timeout",
                            "buffer_pool", NULL};
    const char *snapshot, *load, *live;
    int reader;
    Py_ssize_t memory_limit, sort_memory, buffer_pool;
    PyObject *timeout;
    db_config_t config;
    db_status_t status;
    db_t *db;
    Connection *c;
    (void)self;
    snapshot = load = live = NULL;
    reader = 0;
    memory_limit = sort_memory = buffer_pool = -1;
    timeout = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|$zzzpnnOn:connect", names, &snapshot, &load,
                                     &live, &reader, &memory_limit, &sort_memory, &timeout, &buffer_pool))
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
    if (buffer_pool >= 0) config.buffer_pool_size = (size_t)buffer_pool;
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
    c->timeout = 0;
    c->timed_out = 0;
    c->armed = 0;
    c->cache = PyDict_New();
    if (!c->cache) { Py_DECREF(c); return NULL; }
    if (set_timeout(c, timeout) < 0) { Py_DECREF(c); return NULL; }
    return (PyObject *)c;
}

static PyMethodDef module_methods[] = {
    {"connect", (PyCFunction)(void (*)(void))dsadb_connect, METH_VARARGS | METH_KEYWORDS,
     "connect(*, snapshot=None, load=None, live=None, reader=False, memory_limit=None, sort_memory=None, "
     "timeout=None, buffer_pool=None)"},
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
    decimal = PyImport_ImportModule("collections");
    if (!decimal) { Py_DECREF(m); return NULL; }
    counter_type = PyObject_GetAttrString(decimal, "Counter");
    Py_DECREF(decimal);
    if (!counter_type) { Py_DECREF(m); return NULL; }
    DsadbError = PyErr_NewException("dsadb.Error", NULL, NULL);
    if (!DsadbError) { Py_DECREF(m); return NULL; }
    Py_INCREF(DsadbError);
    if (PyModule_AddObject(m, "Error", DsadbError) < 0) { Py_DECREF(m); return NULL; }
    Py_INCREF(&ConnectionType);
    if (PyModule_AddObject(m, "Connection", (PyObject *)&ConnectionType) < 0) { Py_DECREF(m); return NULL; }
    if (PyModule_AddStringConstant(m, "version", DB_VERSION) < 0) { Py_DECREF(m); return NULL; }
    return m;
}
