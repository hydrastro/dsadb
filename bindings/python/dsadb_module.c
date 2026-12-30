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
 *   table = pyarrow.table(db.arrow("SELECT ..."))      # Arrow, by its stream
 *
 * Prepared statements are cached by SQL text. A connection is not
 * thread-safe; the GIL is held while the engine runs. */
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <string.h>
#include <time.h>
#include "db.h"
#include "db_arrow.h"

#define CACHE_LIMIT 256

static PyObject *DsadbError;
static PyObject *Missing;
typedef struct KeyView KeyView;
typedef struct VectorIndex VectorIndex;
static PyObject *decimal_type, *datetime_type, *date_type, *time_type, *counter_type, *json_dumps;
/* A record literal's quoting (record_text). */
static PyObject *backslash_text, *double_backslash_text, *quote_text, *double_quote_text, *comma_text;

typedef struct {
    PyObject_HEAD
    db_t *db;
    PyObject *cache;               /* str -> capsule holding a db_stmt_t */
    KeyView *views;
    VectorIndex *vector_indexes;
    db_search_stats_t search;
    int search_valid;
    size_t changes;
    double timeout;                /* seconds per statement; 0: none */
    struct timespec deadline;
    int timed_out;
    int graph_busy;
    int armed;                     /* executemany: one deadline for the call */
    PyObject *pool;                /* Its open Pool (borrowed): the database is the pool's. */
} Connection;

/* The error's fields as PostgreSQL's drivers name them (psycopg's
 * diag): the class gives None where an error has none. */
static const char error_tags[] = "Dntsc";
static const char *const error_names[] = {"detail", "constraint", "table", "schema", "column"};

static void error_fields(PyObject *exc, const db_t *db)
{
    size_t i;
    for (i = 0; error_tags[i]; i++) {
        const char *field;
        PyObject *value;
        field = db_last_error_field(db, error_tags[i]);
        if (!field) continue;
        value = PyUnicode_DecodeUTF8(field, (Py_ssize_t)strlen(field), "replace");
        if (!value) { PyErr_Clear(); continue; }
        if (PyObject_SetAttrString(exc, error_names[i], value) < 0) PyErr_Clear();
        Py_DECREF(value);
    }
}

static PyObject *raise_status_at(db_t *db, db_status_t status, Py_ssize_t index)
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
    if (index >= 0) {
        code = PyLong_FromSsize_t(index);
        if (code) {
            PyObject_SetAttrString(exc, "batch_index", code);
            Py_DECREF(code);
        }
    }
    if (e && e->code == status) error_fields(exc, db);
    PyErr_SetObject(DsadbError, exc);
    Py_DECREF(exc);
    return NULL;
}

static PyObject *raise_status(db_t *db, db_status_t status)
{
    return raise_status_at(db, status, -1);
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

/* A parameter that wants a JSONB document: a str is its JSON text, any
 * other value (dict, list, number, bool) what json.dumps makes of it. */
static int bind_document(db_stmt_t *stmt, size_t i, PyObject *v, db_t *db)
{
    PyObject *text;
    const char *data;
    Py_ssize_t size;
    db_status_t status;
    if (PyUnicode_Check(v)) {
        text = v;
        Py_INCREF(text);
    } else {
        text = PyObject_CallFunctionObjArgs(json_dumps, v, NULL);
        if (!text) return -1;
    }
    data = PyUnicode_AsUTF8AndSize(text, &size);
    status = data ? db_bind_untyped(stmt, i, data, (size_t)size) : DB_ERROR;
    Py_DECREF(text);
    if (!data) return -1;
    if (status != DB_OK) {
        raise_status(db, status);
        return -1;
    }
    return 0;
}

/* An item of a tuple as a record literal's field: its text, quoted as
 * record_out quotes one (empty, or holding a quote, a backslash, a
 * parenthesis, a comma or a space), "" for an empty string. */
static PyObject *record_text(PyObject *v, int depth);

static PyObject *field_text(PyObject *item, int depth)
{
    PyObject *text, *quoted;
    const char *data;
    Py_ssize_t size, k;
    int quote;
    if (PyTuple_Check(item)) text = record_text(item, depth + 1);
    else if (PyBool_Check(item)) text = PyUnicode_FromString(item == Py_True ? "t" : "f");
    else if (PyBytes_Check(item) || PyByteArray_Check(item)) {
        PyObject *hex;
        hex = PyObject_CallMethod(item, "hex", NULL);
        text = hex ? PyUnicode_FromFormat("\\x%U", hex) : NULL;
        Py_XDECREF(hex);
    } else if (PyUnicode_Check(item)) {
        Py_INCREF(item);
        text = item;
    } else if (PyList_Check(item) || PyAnySet_Check(item) || PyDict_Check(item)) {
        PyErr_SetString(PyExc_TypeError, "a tuple parameter's items are scalars or tuples");
        return NULL;
    } else if (PyObject_IsInstance(item, datetime_type) == 1) text = PyObject_CallMethod(item, "isoformat", "s", " ");
    else text = PyObject_Str(item);
    if (!text) return NULL;
    data = PyUnicode_AsUTF8AndSize(text, &size);
    if (!data) {
        Py_DECREF(text);
        return NULL;
    }
    quote = size == 0;
    for (k = 0; k < size && !quote; k++)
        quote = data[k] == '"' || data[k] == '\\' || data[k] == '(' || data[k] == ')' || data[k] == ',' ||
                data[k] == ' ' || (data[k] >= '\t' && data[k] <= '\r');
    if (!quote) return text;
    {
        PyObject *a, *b;
        a = PyUnicode_Replace(text, backslash_text, double_backslash_text, -1);
        b = a ? PyUnicode_Replace(a, quote_text, double_quote_text, -1) : NULL;
        quoted = b ? PyUnicode_FromFormat("\"%U\"", b) : NULL;
        Py_XDECREF(a);
        Py_XDECREF(b);
    }
    Py_DECREF(text);
    return quoted;
}

/* A tuple: the composite value's text as record_in reads it, None an
 * empty field (NULL). */
static PyObject *record_text(PyObject *v, int depth)
{
    PyObject *pieces, *item, *joined, *result;
    Py_ssize_t i, n;
    if (depth > 32) {
        PyErr_SetString(PyExc_ValueError, "a tuple parameter nests too deeply");
        return NULL;
    }
    n = PyTuple_GET_SIZE(v);
    pieces = PyList_New(n);
    if (!pieces) return NULL;
    for (i = 0; i < n; i++) {
        item = PyTuple_GET_ITEM(v, i);
        item = item == Py_None ? PyUnicode_FromString("") : field_text(item, depth);
        if (!item) {
            Py_DECREF(pieces);
            return NULL;
        }
        PyList_SET_ITEM(pieces, i, item);
    }
    joined = PyUnicode_Join(comma_text, pieces);
    Py_DECREF(pieces);
    if (!joined) return NULL;
    result = PyUnicode_FromFormat("(%U)", joined);
    Py_DECREF(joined);
    return result;
}

static int bind_one(db_stmt_t *stmt, size_t i, PyObject *v, db_t *db)
{
    db_status_t status;
    if (v != Py_None && db_parameter_type(stmt, i) == DB_JSONB && !PyBytes_Check(v) && !PyByteArray_Check(v))
        return bind_document(stmt, i, v, db);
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
    else if (PyTuple_Check(v)) {
        /* A tuple: a composite value, as its record literal. */
        PyObject *text;
        const char *data;
        Py_ssize_t size;
        text = record_text(v, 0);
        if (!text) return -1;
        data = PyUnicode_AsUTF8AndSize(text, &size);
        status = data ? db_bind_text(stmt, i, data, (size_t)size) : DB_ERROR;
        Py_DECREF(text);
        if (!data) return -1;
    }
    else if (PyAnySet_Check(v)) {
        /* A set or frozenset: a multiset of its elements, once each. */
        PyObject *list;
        int result;
        list = PySequence_List(v);
        if (!list) return -1;
        result = bind_list(stmt, i, list, db, DB_MULTISET);
        Py_DECREF(list);
        return result;
    }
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
    else if (PyDict_Check(v)) {
        /* A dict (not a Counter, a multiset above): its JSON text (a CQL
         * map, a JSON column). */
        PyObject *text;
        const char *data;
        Py_ssize_t size;
        text = PyObject_CallFunctionObjArgs(json_dumps, v, NULL);
        if (!text) return -1;
        data = PyUnicode_AsUTF8AndSize(text, &size);
        status = data ? db_bind_text(stmt, i, data, (size_t)size) : DB_ERROR;
        Py_DECREF(text);
        if (!data) return -1;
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

/* A composite value: a tuple of its fields, each converted as a one-row
 * vector of the field's type would be. */
static PyObject *record_cell(const db_text_t *view)
{
    PyObject *tuple, *item;
    db_vector_t field;
    db_text_t text;
    char buffer[DB_ELEMENT_BUFFER];
    unsigned char valid;
    size_t offset, i, count;
    long integer;
    int type, ok;
    count = db_record_size(view);
    tuple = PyTuple_New((Py_ssize_t)count);
    if (!tuple) return NULL;
    field.valid = &valid;
    field.integers = &integer;
    field.texts = &text;
    field.reals = NULL;
    offset = 0;
    for (i = 0; i < count && db_record_next(view, &offset, &type, &ok, &integer, &text, buffer); i++) {
        field.type = (db_type_t)type;
        valid = (unsigned char)ok;
        item = cell(&field, 0);
        if (!item) {
            Py_DECREF(tuple);
            return NULL;
        }
        PyTuple_SET_ITEM(tuple, (Py_ssize_t)i, item);
    }
    for (; i < count; i++) {
        Py_INCREF(Py_None);
        PyTuple_SET_ITEM(tuple, (Py_ssize_t)i, Py_None);
    }
    return tuple;
}

static PyObject *cell(const db_vector_t *v, size_t r)
{
    const db_text_t *t;
    if (!v->valid[r]) Py_RETURN_NONE;
    if (v->type >= DB_ARRAY) return collection_cell(v->type, &v->texts[r]);
    if (v->type == DB_RECORD) return record_cell(&v->texts[r]);
    switch (v->type) {
    case DB_INTEGER: return PyLong_FromLong(v->integers[r]);
    case DB_BOOLEAN: return PyBool_FromLong(v->integers[r]);
    case DB_TEXT:
        t = &v->texts[r];
        return PyUnicode_DecodeUTF8(t->data, (Py_ssize_t)t->size, "surrogateescape");
    case DB_BINARY:
        t = &v->texts[r];
        return PyBytes_FromStringAndSize(t->data, (Py_ssize_t)t->size);
    case DB_JSONB: {
        /* A document as its JSON text, as PostgreSQL prints jsonb. */
        PyObject *text;
        char *json;
        size_t n;
        n = db_jsonb_view_text(&v->texts[r], NULL, 0);
        json = (char *)PyMem_Malloc(n + 1);
        if (!json) return PyErr_NoMemory();
        (void)db_jsonb_view_text(&v->texts[r], json, n);
        text = PyUnicode_DecodeUTF8(json, (Py_ssize_t)n, "strict");
        PyMem_Free(json);
        return text;
    }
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

/* The memory budget ran out while other statements sat in the cache,
 * holding their result buffers. A failed statement leaves nothing behind,
 * inside an explicit transaction too, which stays open: the cache is let
 * go and the statement tried once more. */
static int budget_spent(Connection *c, db_status_t status)
{
    const db_error_t *e;
    if (status != DB_LIMIT || PyDict_GET_SIZE(c->cache) < 2) return 0;
    e = db_last_error(c->db);
    return e && !strcmp(e->sqlstate, "53200");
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
    if (status != DB_OK && budget_spent(c, status)) {
        clear_cache(c);
        status = db_prepare(c->db, text, &stmt);
    }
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
    if (c->graph_busy) { raise_module("55000", "graph query in progress"); return -1; }
    if (c->pool) { raise_module("55000", "the database is its pool's while the pool is open"); return -1; }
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

/* A dict's values for $name parameters: each index takes the value of
 * its name (a name in a subquery too); a ? has none. */
static int bind_named(Connection *c, db_stmt_t *stmt, PyObject *params, size_t n)
{
    PyObject *value;
    const char *name;
    char message[200];
    size_t i;
    for (i = 0; i < n; i++) {
        name = db_parameter_name(stmt, i + 1);
        if (!name) {
            raise_module("07001", "a ? parameter takes its value from a sequence, not a dict");
            return -1;
        }
        value = PyDict_GetItemString(params, name);
        if (!value) {
            sprintf(message, "no value for parameter $%.120s", name);
            raise_module("07001", message);
            return -1;
        }
        if (bind_one(stmt, i + 1, value, c->db) < 0) return -1;
    }
    return 0;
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
    if (params && PyDict_Check(params)) {
        if (bind_named(c, stmt, params, n) < 0) return NULL;
    } else if (params && params != Py_None) {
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
    c->search_valid = 0;
    status = db_execute(stmt);
    if (status != DB_OK) {
        db_reset(stmt);
        if (retry && (stale(c->db, status) || budget_spent(c, status))) {
            *retry = budget_spent(c, status) ? 2 : 1;
            return NULL;
        }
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
        int spent;
        /* No row has reached the caller: the statement may start over. */
        spent = retry && budget_spent(c, status);
        Py_XDECREF(rows);
        db_reset(stmt);
        if (spent) { *retry = 2; return NULL; }
        return raise_failure(c, status);
    }
    db_search_stats(stmt, &c->search);
    c->search_valid = 1;
    if (!collect) Py_RETURN_NONE;
    return rows;
failed:
    Py_DECREF(rows);
    db_reset(stmt);
    return NULL;
}

/* Run a cached statement, preparing it again if it went stale, and once
 * more with the cache let go if the budget then ran out: a statement made
 * stale by a change of role still finds the cache full. */
static PyObject *run_cached(Connection *c, PyObject *sql, PyObject *params, int collect)
{
    db_stmt_t *stmt;
    PyObject *result;
    int retry, attempt;
    c->search_valid = 0;
    stmt = statement(c, sql);
    if (!stmt) return NULL;
    for (attempt = 0;; attempt++) {
        retry = 0;
        result = run(c, stmt, params, collect, attempt < 2 ? &retry : NULL);
        if (!retry) return result;
        if (retry == 2) clear_cache(c);
        else if (PyDict_DelItem(c->cache, sql) < 0) return NULL;
        stmt = statement(c, sql);
        if (!stmt) return NULL;
    }
}

static PyObject *Connection_execute(Connection *c, PyObject *args)
{
    PyObject *sql, *params;
    params = NULL;
    if (!PyArg_ParseTuple(args, "U|O:execute", &sql, &params)) return NULL;
    if (check_open(c) < 0) return NULL;
    return run_cached(c, sql, params, 1);
}

#ifdef DB_ARROW
/* Arrow (db_arrow.h): Connection.arrow runs a statement of its own and
 * returns an object with __arrow_c_stream__, Arrow's PyCapsule
 * interface, which pyarrow.table, polars.DataFrame and DuckDB read. The
 * stream keeps the statement and the connection until it is released,
 * and takes the GIL to read, so the GIL keeps the connection to one
 * caller at a time even when the reader runs on another thread. */
typedef struct {
    PyObject_HEAD
    PyObject *connection;
    db_stmt_t *stmt;               /* Until __arrow_c_stream__ hands it on. */
    size_t chunk_rows;
} ArrowResult;

typedef struct {
    struct ArrowArrayStream inner;
    db_stmt_t *stmt;
    PyObject *connection;
} gil_stream_t;

static int gil_get_schema(struct ArrowArrayStream *s, struct ArrowSchema *out)
{
    gil_stream_t *g;
    PyGILState_STATE state;
    int rc;
    g = (gil_stream_t *)s->private_data;
    state = PyGILState_Ensure();
    rc = g->inner.get_schema(&g->inner, out);
    PyGILState_Release(state);
    return rc;
}

static int gil_get_next(struct ArrowArrayStream *s, struct ArrowArray *out)
{
    gil_stream_t *g;
    PyGILState_STATE state;
    int rc;
    g = (gil_stream_t *)s->private_data;
    state = PyGILState_Ensure();
    rc = g->inner.get_next(&g->inner, out);
    PyGILState_Release(state);
    return rc;
}

static const char *gil_last_error(struct ArrowArrayStream *s)
{
    gil_stream_t *g;
    g = (gil_stream_t *)s->private_data;
    return g->inner.get_last_error(&g->inner);
}

static void gil_release(struct ArrowArrayStream *s)
{
    gil_stream_t *g;
    PyGILState_STATE state;
    if (!s->release) return;
    g = (gil_stream_t *)s->private_data;
    state = PyGILState_Ensure();
    if (g->inner.release) g->inner.release(&g->inner);
    db_finalize(g->stmt);
    Py_XDECREF(g->connection);
    PyGILState_Release(state);
    free(g);
    s->release = NULL;
}

static void stream_capsule_free(PyObject *capsule)
{
    struct ArrowArrayStream *s;
    s = (struct ArrowArrayStream *)PyCapsule_GetPointer(capsule, "arrow_array_stream");
    if (!s) {
        PyErr_Clear();
        return;
    }
    if (s->release) s->release(s);
    free(s);
}

static PyObject *ArrowResult_stream(ArrowResult *self, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"requested_schema", NULL};
    PyObject *requested, *capsule;
    struct ArrowArrayStream *s;
    gil_stream_t *g;
    requested = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O:__arrow_c_stream__", names, &requested)) return NULL;
    if (!self->stmt) return raise_module("55000", "the Arrow result was read already");
    s = (struct ArrowArrayStream *)calloc(1, sizeof(*s));
    g = (gil_stream_t *)calloc(1, sizeof(*g));
    if (!s || !g) {
        free(s);
        free(g);
        return PyErr_NoMemory();
    }
    if (db_arrow_stream(self->stmt, self->chunk_rows, &g->inner) != DB_OK) {
        free(s);
        free(g);
        return PyErr_NoMemory();
    }
    g->stmt = self->stmt;
    g->connection = self->connection;
    self->stmt = NULL;
    self->connection = NULL;
    s->get_schema = gil_get_schema;
    s->get_next = gil_get_next;
    s->get_last_error = gil_last_error;
    s->release = gil_release;
    s->private_data = g;
    capsule = PyCapsule_New(s, "arrow_array_stream", stream_capsule_free);
    if (!capsule) {
        gil_release(s);
        free(s);
    }
    return capsule;
}

static void ArrowResult_dealloc(ArrowResult *self)
{
    if (self->stmt) db_finalize(self->stmt);
    Py_XDECREF(self->connection);
    Py_TYPE(self)->tp_free((PyObject *)self);
}

static PyMethodDef ArrowResult_methods[] = {
    {"__arrow_c_stream__", (PyCFunction)(void (*)(void))ArrowResult_stream, METH_VARARGS | METH_KEYWORDS,
     "__arrow_c_stream__(requested_schema=None) -> PyCapsule of an ArrowArrayStream (once)."},
    {NULL, NULL, 0, NULL}
};

static PyTypeObject ArrowResultType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "dsadb.ArrowResult",
    sizeof(ArrowResult),
};

static PyObject *Connection_arrow(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"sql", "params", "chunk_rows", NULL};
    PyObject *sql, *params;
    Py_ssize_t chunk_rows;
    ArrowResult *result;
    db_stmt_t *stmt;
    db_status_t status;
    const char *text;
    size_t i, n;
    params = Py_None;
    chunk_rows = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "U|On:arrow", names, &sql, &params, &chunk_rows)) return NULL;
    if (chunk_rows < 0) {
        PyErr_SetString(PyExc_ValueError, "chunk_rows must not be negative");
        return NULL;
    }
    if (check_open(c) < 0) return NULL;
    text = PyUnicode_AsUTF8(sql);
    if (!text) return NULL;
    status = db_prepare(c->db, text, &stmt);
    if (status != DB_OK) return raise_status(c->db, status);
    db_raw_doubles(stmt, 1);
    n = db_parameter_count(stmt);
    if (PyDict_Check(params)) {
        if (bind_named(c, stmt, params, n) < 0) { db_finalize(stmt); return NULL; }
    } else if (params != Py_None) {
        PyObject *seq;
        seq = PySequence_Fast(params, "parameters must be a sequence");
        if (!seq) { db_finalize(stmt); return NULL; }
        if ((size_t)PySequence_Fast_GET_SIZE(seq) != n) {
            Py_DECREF(seq);
            db_finalize(stmt);
            return raise_module("07001", "wrong number of parameters");
        }
        for (i = 0; i < n; i++)
            if (bind_one(stmt, i + 1, PySequence_Fast_GET_ITEM(seq, i), c->db) < 0) {
                Py_DECREF(seq);
                db_finalize(stmt);
                return NULL;
            }
        Py_DECREF(seq);
    } else if (n) {
        db_finalize(stmt);
        return raise_module("07001", "wrong number of parameters");
    }
    arm_timeout(c);
    status = db_execute(stmt);
    if (status != DB_OK) {
        PyObject *raised;
        raised = raise_failure(c, status);
        db_finalize(stmt);
        return raised;
    }
    result = PyObject_New(ArrowResult, &ArrowResultType);
    if (!result) { db_finalize(stmt); return NULL; }
    Py_INCREF(c);
    result->connection = (PyObject *)c;
    result->stmt = stmt;
    result->chunk_rows = (size_t)chunk_rows;
    return (PyObject *)result;
}

/* Connection.import_arrow(table, data, create=False): the rows of an
 * Arrow stream (an object with __arrow_c_stream__, as pyarrow's and
 * polars' tables and Connection.arrow's results are, or such a capsule)
 * into a table, every row or none (db_arrow_import); the rows inserted.
 * The stream is moved out of its capsule and read to its end. */
static PyObject *Connection_import_arrow(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"table", "data", "create", NULL};
    PyObject *table, *data, *capsule;
    struct ArrowArrayStream *source, stream;
    const char *name;
    size_t rows;
    db_status_t status;
    int create;
    create = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "UO|p:import_arrow", names, &table, &data, &create)) return NULL;
    if (check_open(c) < 0) return NULL;
    name = PyUnicode_AsUTF8(table);
    if (!name) return NULL;
    if (PyCapsule_IsValid(data, "arrow_array_stream")) {
        capsule = data;
        Py_INCREF(capsule);
    } else if (PyObject_HasAttrString(data, "__arrow_c_stream__")) {
        capsule = PyObject_CallMethod(data, "__arrow_c_stream__", NULL);
        if (!capsule) return NULL;
    } else {
        PyErr_SetString(PyExc_TypeError, "import_arrow reads an object with __arrow_c_stream__");
        return NULL;
    }
    source = (struct ArrowArrayStream *)PyCapsule_GetPointer(capsule, "arrow_array_stream");
    if (!source) {
        Py_DECREF(capsule);
        return NULL;
    }
    if (!source->release) {
        Py_DECREF(capsule);
        return raise_module("55000", "the Arrow stream was read already");
    }
    stream = *source;
    source->release = NULL;
    /* Room for the import: the cached statements let go. */
    clear_cache(c);
    c->search_valid = 0;
    status = db_arrow_import(c->db, name, &stream, create ? DB_ARROW_CREATE : 0, &rows);
    Py_DECREF(capsule);
    if (status != DB_OK) return raise_status(c->db, status);
    c->changes = rows;
    return PyLong_FromSize_t(rows);
}
#endif

static PyObject *graph_tuple(const db_graph_path_t *path)
{
    size_t i;
    PyObject *result, *value;
    if (!path->count) Py_RETURN_NONE;
    result = PyTuple_New((Py_ssize_t)path->count);
    if (!result) return NULL;
    for (i = 0; i < path->count; i++) {
        value = PyLong_FromLong(path->ids[i]);
        if (!value) { Py_DECREF(result); return NULL; }
        PyTuple_SET_ITEM(result, (Py_ssize_t)i, value);
    }
    return result;
}

/* Materialize the parameters before borrowing the cached projection.
 * A batch and a single path share the binding and stale-plan handling. */
static PyObject *run_graph(Connection *c, PyObject *sql, const char *way, PyObject *depth,
                           PyObject *params, db_graph_pair_t *pairs, size_t count,
                           db_graph_path_t *paths, size_t *distances, int batch)
{
    db_graph_direction_t direction;
    db_stmt_t *s;
    db_status_t status;
    PyObject *seq, *result, *value;
    size_t i, n, limit = (size_t)-1;
    int attempt;
    if (!strcmp(way, "out")) direction = DB_GRAPH_OUT;
    else if (!strcmp(way, "in")) direction = DB_GRAPH_IN;
    else if (!strcmp(way, "either")) direction = DB_GRAPH_EITHER;
    else { PyErr_SetString(PyExc_ValueError, "expected out, in or either"); return NULL; }
    if (depth != Py_None) {
        if (!PyLong_CheckExact(depth)) {
            PyErr_SetString(PyExc_TypeError, "max_hops must be an integer or None");
            return NULL;
        }
        limit = PyLong_AsSize_t(depth);
        if (PyErr_Occurred()) return NULL;
    }
    seq = params == Py_None ? PyTuple_New(0) : PySequence_Tuple(params);
    if (!seq) return NULL;
    result = NULL;
    n = (size_t)PyTuple_GET_SIZE(seq);
    if (check_open(c) < 0) goto done;
    c->search_valid = 0;
    arm_timeout(c);
    for (attempt = 0; attempt < 2; attempt++) {
        s = statement(c, sql);
        if (!s) goto done;
        if (n != db_parameter_count(s)) {
            raise_module("07001", "wrong number of graph parameters");
            goto done;
        }
        for (i = 0; i < n; i++)
            if (bind_one(s, i+1, PyTuple_GET_ITEM(seq, (Py_ssize_t)i), c->db) < 0) goto done;
        if (distances) status = db_graph_distances(s, pairs, count, direction, limit, distances);
        else status = db_graph_shortest_paths(s, pairs, count, direction, limit, paths);
        if (status == DB_OK) break;
        if (attempt || !stale(c->db, status)) { raise_failure(c, status); goto done; }
        if (PyDict_DelItem(c->cache, sql) < 0) goto done;
    }
    c->changes = 0;
    if (!batch) result = graph_tuple(paths);
    else {
        result = PyList_New((Py_ssize_t)count);
        if (result) for (i = 0; i < count; i++) {
            if (!distances) value = graph_tuple(paths + i);
            else if (distances[i] == DB_GRAPH_UNREACHABLE) { Py_INCREF(Py_None); value = Py_None; }
            else value = PyLong_FromSize_t(distances[i]);
            if (!value) { Py_CLEAR(result); break; }
            PyList_SET_ITEM(result, (Py_ssize_t)i, value);
        }
    }
    if (paths) for (i = 0; i < count; i++) db_graph_path_destroy(c->db, paths + i);
done:
    Py_DECREF(seq);
    return result;
}

static PyObject *Connection_graph_shortest_path(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"sql", "start", "target", "direction", "max_hops", "params", NULL};
    db_graph_pair_t pair;
    db_graph_path_t path;
    const char *way = "out";
    PyObject *sql, *depth = Py_None, *params = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Ull|sOO:graph_shortest_path", names,
                                     &sql, &pair.start, &pair.target, &way, &depth, &params)) return NULL;
    return run_graph(c, sql, way, depth, params, &pair, 1, &path, NULL, 0);
}

static PyObject *Connection_graph_definition(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"name", NULL};
    db_graph_definition_t definition;
    const db_graph_vertex_mapping_t *v;
    const db_graph_edge_mapping_t *e;
    const char *name;
    db_status_t status;
    size_t i;
    PyObject *vertices, *edges, *row, *result;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "s:graph_definition", names, &name)) return NULL;
    if (check_open(c) < 0) return NULL;
    c->search_valid = 0;
    arm_timeout(c);
    status = db_graph_inspect(c->db, name, &definition);
    if (status != DB_OK) return raise_failure(c, status);
    c->changes = 0;
    vertices = PyTuple_New((Py_ssize_t)definition.vertex_count);
    if (!vertices) return NULL;
    edges = PyTuple_New((Py_ssize_t)definition.edge_count);
    if (!edges) { Py_DECREF(vertices); return NULL; }
    result = NULL;
    for (i = 0; i < definition.vertex_count; i++) {
        v = definition.vertices + i;
        row = Py_BuildValue("{s:s,s:s,s:s}", "label", v->label, "table", v->table, "key", v->key);
        if (!row) goto done;
        PyTuple_SET_ITEM(vertices, (Py_ssize_t)i, row);
    }
    for (i = 0; i < definition.edge_count; i++) {
        e = definition.edges + i;
        row = Py_BuildValue("{s:s,s:s,s:s,s:s,s:s,s:s,s:s}", "label", e->label, "table", e->table,
                            "key", e->key, "source_label", e->source_label, "source_key", e->source_key,
                            "destination_label", e->destination_label, "destination_key", e->destination_key);
        if (!row) goto done;
        PyTuple_SET_ITEM(edges, (Py_ssize_t)i, row);
    }
    result = Py_BuildValue("{s:O,s:O}", "vertices", vertices, "edges", edges);
done:
    Py_DECREF(vertices);
    Py_DECREF(edges);
    return result;
}

static PyObject *Connection_graph_named_shortest_path(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"name", "start", "target", "direction", "max_hops", NULL};
    db_graph_direction_t direction;
    db_graph_path_t path;
    db_status_t status;
    PyObject *result, *depth = Py_None;
    const char *name, *way = "out";
    long start, target;
    size_t limit = (size_t)-1;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "sll|sO:graph_named_shortest_path", names,
                                     &name, &start, &target, &way, &depth)) return NULL;
    if (!strcmp(way, "out")) direction = DB_GRAPH_OUT;
    else if (!strcmp(way, "in")) direction = DB_GRAPH_IN;
    else if (!strcmp(way, "either")) direction = DB_GRAPH_EITHER;
    else { PyErr_SetString(PyExc_ValueError, "expected out, in or either"); return NULL; }
    if (depth != Py_None) {
        if (!PyLong_CheckExact(depth)) {
            PyErr_SetString(PyExc_TypeError, "max_hops must be an integer or None");
            return NULL;
        }
        limit = PyLong_AsSize_t(depth);
        if (PyErr_Occurred()) return NULL;
    }
    if (check_open(c) < 0) return NULL;
    c->search_valid = 0;
    arm_timeout(c);
    status = db_graph_named_shortest_path(c->db, name, start, target, direction, limit, &path);
    if (status != DB_OK) return raise_failure(c, status);
    c->changes = 0;
    result = graph_tuple(&path);
    db_graph_path_destroy(c->db, &path);
    return result;
}

static PyObject *graph_batch(Connection *c, PyObject *args, PyObject *kwargs, int hops_only)
{
    static char *names[] = {"sql", "pairs", "direction", "max_hops", "params", NULL};
    db_graph_pair_t *pairs;
    db_graph_path_t *paths = NULL;
    size_t *distances = NULL;
    const char *format = hops_only ? "UO|sOO:graph_distances" : "UO|sOO:graph_shortest_paths";
    const char *way = "out";
    PyObject *sql, *input, *depth = Py_None, *params = Py_None, *seq, *pair, *result = NULL;
    Py_ssize_t i, n;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, format, names,
                                     &sql, &input, &way, &depth, &params)) return NULL;
    if (check_open(c) < 0) return NULL;
    seq = PySequence_Tuple(input);
    if (!seq) return NULL;
    n = PyTuple_GET_SIZE(seq);
    pairs = (db_graph_pair_t *)PyMem_Calloc((size_t)n, sizeof(*pairs));
    if (hops_only) distances = (size_t *)PyMem_Calloc((size_t)n, sizeof(*distances));
    else paths = (db_graph_path_t *)PyMem_Calloc((size_t)n, sizeof(*paths));
    if (n && (!pairs || (!paths && !distances))) { PyErr_NoMemory(); goto done; }
    for (i = 0; i < n; i++) {
        pair = PySequence_Tuple(PyTuple_GET_ITEM(seq, i));
        if (!pair) goto done;
        if (PyTuple_GET_SIZE(pair) != 2) {
            Py_DECREF(pair);
            PyErr_SetString(PyExc_ValueError, "expected (start, target) pairs");
            goto done;
        }
        pairs[i].start = PyLong_AsLong(PyTuple_GET_ITEM(pair, 0));
        if (!PyErr_Occurred()) pairs[i].target = PyLong_AsLong(PyTuple_GET_ITEM(pair, 1));
        Py_DECREF(pair);
        if (PyErr_Occurred()) goto done;
    }
    result = run_graph(c, sql, way, depth, params, pairs, (size_t)n, paths, distances, 1);
done:
    PyMem_Free(distances);
    PyMem_Free(paths);
    PyMem_Free(pairs);
    Py_DECREF(seq);
    return result;
}

static PyObject *Connection_graph_shortest_paths(Connection *c, PyObject *args, PyObject *kwargs)
{
    return graph_batch(c, args, kwargs, 0);
}

static PyObject *Connection_graph_distances(Connection *c, PyObject *args, PyObject *kwargs)
{
    return graph_batch(c, args, kwargs, 1);
}

/* Preserve both SQL NULL and a missing row. Materialize arguments before
 * borrowing a statement, as a Python iterator may run arbitrary code. */
static PyObject *Connection_lookup_integers(Connection *c, PyObject *args)
{
    PyObject *sql, *source, *seq, *result, *item, *value;
    db_integer_hit_t *hits;
    db_stmt_t *stmt;
    long *keys;
    Py_ssize_t i, n;
    db_status_t status;
    if (!PyArg_ParseTuple(args, "UO:lookup_integers", &sql, &source)) return NULL;
    if (check_open(c) < 0) return NULL;
    seq = PySequence_Tuple(source);
    if (!seq) return NULL;
    n = PyTuple_GET_SIZE(seq);
    keys = (long *)PyMem_Calloc((size_t)n, sizeof(*keys));
    hits = (db_integer_hit_t *)PyMem_Calloc((size_t)n, sizeof(*hits));
    result = NULL;
    if (!keys || !hits) { PyErr_NoMemory(); goto done; }
    for (i = 0; i < n; i++) {
        item = PyTuple_GET_ITEM(seq, i);
        if (!PyLong_Check(item)) { PyErr_SetString(PyExc_TypeError, "expected integer keys"); goto done; }
        keys[i] = PyLong_AsLong(item);
        if (PyErr_Occurred()) goto done;
    }
    if (check_open(c) < 0) goto done;
    stmt = statement(c, sql);
    if (!stmt) goto done;
    arm_timeout(c);
    c->search_valid = 0;
    status = db_lookup_integers(stmt, keys, (size_t)n, hits);
    if (stale(c->db, status)) {
        if (PyDict_DelItem(c->cache, sql) < 0) goto done;
        stmt = statement(c, sql);
        if (!stmt) goto done;
        status = db_lookup_integers(stmt, keys, (size_t)n, hits);
    }
    if (status != DB_OK) { raise_failure(c, status); db_reset(stmt); goto done; }
    c->changes = 0;
    result = PyList_New(n);
    if (!result) goto done;
    for (i = 0; i < n; i++) {
        value = hits[i].valid ? PyLong_FromLong(hits[i].value) : NULL;
        if (hits[i].valid && !value) { Py_CLEAR(result); goto done; }
        item = PyTuple_Pack(2, hits[i].found ? Py_True : Py_False, value ? value : Py_None);
        Py_XDECREF(value);
        if (!item) { Py_CLEAR(result); goto done; }
        PyList_SET_ITEM(result, i, item);
    }
done:
    PyMem_Free(keys);
    PyMem_Free(hits);
    Py_DECREF(seq);
    return result;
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

/* Maps own the connection. A non-owning linked list lets an explicit
 * connection close finalize outstanding views, including cached plans. */
struct KeyView {
    PyObject_HEAD
    db_kv_t *map;
    Connection *connection;
    KeyView *prev, *next;
};

static PyTypeObject KeyViewType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "dsadb.IntegerMap",
    sizeof(KeyView),
};

static void unlink_view(KeyView *m)
{
    if (!m->map) return;
    if (m->prev) m->prev->next = m->next;
    else m->connection->views = m->next;
    if (m->next) m->next->prev = m->prev;
    db_kv_close(m->map);
    m->map = NULL;
    m->prev = m->next = NULL;
    Py_CLEAR(m->connection);
}

static void KeyView_dealloc(KeyView *m)
{
    unlink_view(m);
    Py_TYPE(m)->tp_free((PyObject *)m);
}

static PyObject *KeyView_close(KeyView *m, PyObject *unused)
{
    (void)unused;
    unlink_view(m);
    Py_RETURN_NONE;
}

static PyObject *Connection_kv(Connection *c, PyObject *args, PyObject *kw)
{
    static char *names[] = {"table", "key", "value", "expiry", NULL};
    const char *table, *key, *value, *expiry = NULL;
    KeyView *m;
    db_kv_t *map;
    db_status_t status;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "sss|z:kv", names,
                                     &table, &key, &value, &expiry)) return NULL;
    if (check_open(c) < 0) return NULL;
    status = expiry ? db_kv_open_expiring(c->db, table, key, value, expiry, &map) :
                      db_kv_open(c->db, table, key, value, &map);
    if (status != DB_OK) return raise_status(c->db, status);
    m = PyObject_New(KeyView, &KeyViewType);
    if (!m) { db_kv_close(map); return NULL; }
    Py_INCREF(c);
    m->connection = c;
    m->map = map;
    m->prev = NULL;
    m->next = c->views;
    if (c->views) c->views->prev = m;
    c->views = m;
    return (PyObject *)m;
}

static int view_ready(KeyView *m)
{
    if (!m->map) {
        PyErr_SetString(PyExc_ValueError, "closed integer map");
        return 0;
    }
    arm_timeout(m->connection);
    m->connection->changes = 0;
    m->connection->search_valid = 0;
    return 1;
}

static int integer_arg(PyObject *v, long *x)
{
    if (!PyLong_Check(v)) {
        PyErr_SetString(PyExc_TypeError, "expected an integer");
        return 0;
    }
    *x = PyLong_AsLong(v);
    return !PyErr_Occurred();
}

static int view_state(PyObject *v, db_integer_hit_t *state)
{
    state->found = v != Missing;
    state->valid = state->found && v != Py_None;
    state->value = 0;
    return !state->valid || integer_arg(v, &state->value);
}

static PyObject *view_value(const db_integer_hit_t *hit)
{
    if (!hit->found) { Py_INCREF(Missing); return Missing; }
    if (!hit->valid) Py_RETURN_NONE;
    return PyLong_FromLong(hit->value);
}

/* A map of other values: INTEGER and BIGINT as int, BOOLEAN as bool,
 * DOUBLE PRECISION as float, TEXT as str, BYTEA as bytes and JSONB as
 * its JSON text, as execute returns them. */
static int typed_map(KeyView *m)
{
    return m->map && db_kv_value_type(m->map) != DB_INTEGER;
}

static PyObject *map_value(db_type_t type, const db_kv_value_t *v)
{
    if (!v->found) { Py_INCREF(Missing); return Missing; }
    if (!v->valid) Py_RETURN_NONE;
    switch (type) {
    case DB_BOOLEAN: return PyBool_FromLong(v->integer != 0);
    case DB_DOUBLE: return PyFloat_FromDouble(v->real);
    case DB_TEXT: return PyUnicode_DecodeUTF8(v->data, (Py_ssize_t)v->size, "surrogateescape");
    case DB_BINARY: return PyBytes_FromStringAndSize(v->data, (Py_ssize_t)v->size);
    case DB_JSONB: return PyUnicode_DecodeUTF8(v->data, (Py_ssize_t)v->size, "strict");
    default: return PyLong_FromLong(v->integer);
    }
}

static int map_type_error(const char *what)
{
    PyErr_Format(PyExc_TypeError, "expected %s", what);
    return 0;
}

/* A Python value (dsadb.MISSING, None or one of the column's type) as a
 * map value. Its bytes are borrowed from v, or from *keep: a new
 * reference the caller holds until the call returns. */
static int map_arg(db_type_t type, PyObject *v, db_kv_value_t *out, PyObject **keep)
{
    const char *data;
    Py_ssize_t size;
    memset(out, 0, sizeof(*out));
    *keep = NULL;
    out->found = v != Missing;
    out->valid = out->found && v != Py_None;
    if (!out->valid) return 1;
    switch (type) {
    case DB_BOOLEAN:
        if (!PyBool_Check(v)) return map_type_error("a bool");
        out->integer = v == Py_True;
        return 1;
    case DB_DOUBLE:
        if (!PyFloat_Check(v) && !PyLong_Check(v)) return map_type_error("a float");
        out->real = PyFloat_AsDouble(v);
        return !PyErr_Occurred();
    case DB_TEXT:
        if (!PyUnicode_Check(v)) return map_type_error("a str");
        data = PyUnicode_AsUTF8AndSize(v, &size);
        break;
    case DB_BINARY:
        if (PyBytes_Check(v)) {
            data = PyBytes_AS_STRING(v);
            size = PyBytes_GET_SIZE(v);
        } else if (PyByteArray_Check(v) || PyMemoryView_Check(v)) {
            *keep = PyBytes_FromObject(v);
            if (!*keep) return 0;
            data = PyBytes_AS_STRING(*keep);
            size = PyBytes_GET_SIZE(*keep);
        } else return map_type_error("bytes");
        break;
    case DB_JSONB:
        /* JSON text, or any value json.dumps writes. */
        if (!PyUnicode_Check(v)) {
            *keep = PyObject_CallFunctionObjArgs(json_dumps, v, NULL);
            if (!*keep) return 0;
            v = *keep;
        }
        data = PyUnicode_AsUTF8AndSize(v, &size);
        break;
    default:
        return integer_arg(v, &out->integer);
    }
    if (!data) return 0;
    out->data = data;
    out->size = (size_t)size;
    return 1;
}

static PyObject *KeyView_get(KeyView *m, PyObject *arg)
{
    long key;
    db_integer_hit_t hit;
    db_kv_value_t value;
    db_status_t status;
    if (!integer_arg(arg, &key) || !view_ready(m)) return NULL;
    if (typed_map(m)) {
        status = db_kv_get_values(m->map, &key, 1, &value);
        if (status != DB_OK) return raise_failure(m->connection, status);
        return map_value(db_kv_value_type(m->map), &value);
    }
    status = db_kv_get(m->map, key, &hit);
    if (status != DB_OK) return raise_failure(m->connection, status);
    return view_value(&hit);
}

static PyObject *typed_many(KeyView *m, const long *keys, Py_ssize_t n)
{
    PyObject *result, *item;
    db_kv_value_t *values;
    db_status_t status;
    Py_ssize_t i;
    values = (db_kv_value_t *)PyMem_Calloc((size_t)n + 1, sizeof(*values));
    if (!values) return PyErr_NoMemory();
    status = db_kv_get_values(m->map, keys, (size_t)n, values);
    if (status != DB_OK) {
        PyMem_Free(values);
        return raise_failure(m->connection, status);
    }
    result = PyList_New(n);
    if (result) for (i = 0; i < n; i++) {
        item = map_value(db_kv_value_type(m->map), values + i);
        if (!item) { Py_CLEAR(result); break; }
        PyList_SET_ITEM(result, i, item);
    }
    PyMem_Free(values);
    return result;
}

static PyObject *KeyView_many(KeyView *m, PyObject *source)
{
    PyObject *seq, *result, *item;
    long *keys;
    db_integer_hit_t *hits;
    db_status_t status;
    Py_ssize_t n, i;
    /* The iterator may close either handle or mutate the table. */
    seq = PySequence_Tuple(source);
    if (!seq) return NULL;
    n = PyTuple_GET_SIZE(seq);
    result = NULL;
    keys = (long *)PyMem_Calloc((size_t)n, sizeof(*keys));
    hits = (db_integer_hit_t *)PyMem_Calloc((size_t)n, sizeof(*hits));
    if (!keys || !hits) { PyErr_NoMemory(); goto done; }
    for (i = 0; i < n; i++)
        if (!integer_arg(PyTuple_GET_ITEM(seq, i), keys+i)) goto done;
    if (!view_ready(m)) goto done;
    if (typed_map(m)) {
        result = typed_many(m, keys, n);
        goto done;
    }
    status = db_kv_get_many(m->map, keys, (size_t)n, hits);
    if (status != DB_OK) { raise_failure(m->connection, status); goto done; }
    result = PyList_New(n);
    if (result) for (i = 0; i < n; i++) {
        item = view_value(hits+i);
        if (!item) { Py_CLEAR(result); break; }
        PyList_SET_ITEM(result, i, item);
    }
done:
    PyMem_Free(keys);
    PyMem_Free(hits);
    Py_DECREF(seq);
    return result;
}

static PyObject *typed_scan(KeyView *m, long low, long high, int reverse, size_t limit)
{
    PyObject *result, *item, *value;
    db_kv_entry_t *entries;
    db_status_t status;
    size_t i, n;
    entries = (db_kv_entry_t *)PyMem_Calloc(limit + 1, sizeof(*entries));
    if (!entries) return PyErr_NoMemory();
    status = db_kv_scan_values(m->map, low, high, reverse, entries, limit, &n);
    if (status != DB_OK) {
        PyMem_Free(entries);
        return raise_failure(m->connection, status);
    }
    result = PyList_New((Py_ssize_t)n);
    if (result) for (i = 0; i < n; i++) {
        value = map_value(db_kv_value_type(m->map), &entries[i].value);
        item = value ? Py_BuildValue("(lN)", entries[i].key, value) : NULL;
        if (!item) { Py_CLEAR(result); break; }
        PyList_SET_ITEM(result, (Py_ssize_t)i, item);
    }
    PyMem_Free(entries);
    return result;
}

/* A continuation key is exclusive, including at the INTEGER extremes.
 * Resolve every Python argument before borrowing the engine handle. */
static PyObject *KeyView_scan(KeyView *m, PyObject *args, PyObject *kw)
{
    static char *names[] = {"low", "high", "limit", "reverse", "after", NULL};
    long low = DB_INTEGER_MIN, high = DB_INTEGER_MAX, after;
    int reverse = 0;
    Py_ssize_t limit = 100;
    PyObject *cursor = Py_None, *result, *item;
    db_kv_pair_t *pairs;
    db_status_t status;
    size_t i, n;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "|llnpO:scan", names,
                                     &low, &high, &limit, &reverse, &cursor)) return NULL;
    if (limit < 0 || limit > DB_INTEGER_MAX || low < DB_INTEGER_MIN || low > DB_INTEGER_MAX ||
        high < DB_INTEGER_MIN || high > DB_INTEGER_MAX) {
        PyErr_SetString(PyExc_ValueError, "range bounds must be INTEGERs and limit must be in [0, 2147483647]");
        return NULL;
    }
    if (cursor != Py_None) {
        if (!integer_arg(cursor, &after)) return NULL;
        if (after < DB_INTEGER_MIN || after > DB_INTEGER_MAX) {
            PyErr_SetString(PyExc_ValueError, "continuation key outside INTEGER range");
            return NULL;
        }
        if (reverse) {
            if (after <= low) limit = 0;
            else if (after <= high) high = after - 1;
        } else {
            if (after >= high) limit = 0;
            else if (after >= low) low = after + 1;
        }
    }
    if (low > high) limit = 0;
    else if (limit && (unsigned long)high - (unsigned long)low < (unsigned long)limit)
        limit = (Py_ssize_t)((unsigned long)high - (unsigned long)low) + 1;
    if (!view_ready(m)) return NULL;
    if (typed_map(m)) return typed_scan(m, low, high, reverse, (size_t)limit);
    pairs = limit ? (db_kv_pair_t *)PyMem_Calloc((size_t)limit, sizeof(*pairs)) : NULL;
    if (limit && !pairs) return PyErr_NoMemory();
    status = db_kv_scan(m->map, low, high, reverse, pairs, (size_t)limit, &n);
    if (status != DB_OK) {
        PyMem_Free(pairs);
        return raise_failure(m->connection, status);
    }
    result = PyList_New((Py_ssize_t)n);
    if (result) for (i = 0; i < n; i++) {
        item = pairs[i].valid ? Py_BuildValue("(ll)", pairs[i].key, pairs[i].value) :
                               Py_BuildValue("(lO)", pairs[i].key, Py_None);
        if (!item) { Py_CLEAR(result); break; }
        PyList_SET_ITEM(result, (Py_ssize_t)i, item);
    }
    PyMem_Free(pairs);
    return result;
}

static PyObject *KeyView_delete_range(KeyView *m, PyObject *args, PyObject *kw)
{
    static char *names[] = {"low", "high", "limit", "reverse", NULL};
    PyObject *cap = Py_None;
    int reverse = 0;
    long low, high, value;
    size_t deleted, limit = DB_KV_ALL;
    db_status_t status;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "ll|Op:delete_range", names,
                                     &low, &high, &cap, &reverse)) return NULL;
    if (cap != Py_None) {
        if (!integer_arg(cap, &value)) return NULL;
        if (value < 0 || value > DB_INTEGER_MAX) {
            PyErr_SetString(PyExc_ValueError, "limit must be in [0, 2147483647]");
            return NULL;
        }
        limit = (size_t)value;
    }
    if (!view_ready(m)) return NULL;
    status = db_kv_delete_range(m->map, low, high, reverse, limit, &deleted);
    if (status != DB_OK) return raise_failure(m->connection, status);
    m->connection->changes = deleted;
    return PyLong_FromSize_t(deleted);
}

static PyObject *KeyView_put(KeyView *m, PyObject *args, PyObject *kw)
{
    static char *names[] = {"key", "value", "ttl", NULL};
    long key, value, seconds = 0;
    PyObject *k, *v, *ttl = Py_None;
    db_status_t status;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "OO|O:put", names, &k, &v, &ttl) ||
        !integer_arg(k, &key)) return NULL;
    if (typed_map(m)) {
        db_kv_value_t typed;
        PyObject *keep;
        if (v == Missing) {
            map_type_error("a value or None");
            return NULL;
        }
        if (!map_arg(db_kv_value_type(m->map), v, &typed, &keep)) return NULL;
        if ((ttl != Py_None && !integer_arg(ttl, &seconds)) || !view_ready(m)) {
            Py_XDECREF(keep);
            return NULL;
        }
        if (ttl != Py_None && !seconds) seconds = -1;
        status = db_kv_put_value(m->map, key, &typed, seconds);
        Py_XDECREF(keep);
        if (status != DB_OK) return raise_failure(m->connection, status);
        m->connection->changes = 1;
        Py_RETURN_NONE;
    }
    if ((v != Py_None && !integer_arg(v, &value)) ||
        (ttl != Py_None && !integer_arg(ttl, &seconds)) || !view_ready(m)) return NULL;
    status = ttl == Py_None ? db_kv_put(m->map, key, v == Py_None ? NULL : &value) :
                             db_kv_put_ttl(m->map, key, v == Py_None ? NULL : &value, seconds);
    if (status != DB_OK) return raise_failure(m->connection, status);
    m->connection->changes = 1;
    Py_RETURN_NONE;
}

static PyObject *KeyView_expire(KeyView *m, PyObject *args)
{
    long key, seconds;
    PyObject *k, *ttl;
    int changed;
    db_status_t status;
    if (!PyArg_ParseTuple(args, "OO:expire", &k, &ttl) || !integer_arg(k, &key) ||
        !integer_arg(ttl, &seconds) || !view_ready(m)) return NULL;
    status = db_kv_expire(m->map, key, seconds, &changed);
    if (status != DB_OK) return raise_failure(m->connection, status);
    m->connection->changes = changed;
    return PyBool_FromLong(changed);
}

static PyObject *KeyView_persist(KeyView *m, PyObject *arg)
{
    long key;
    int changed;
    db_status_t status;
    if (!integer_arg(arg, &key) || !view_ready(m)) return NULL;
    status = db_kv_persist(m->map, key, &changed);
    if (status != DB_OK) return raise_failure(m->connection, status);
    m->connection->changes = changed;
    return PyBool_FromLong(changed);
}

static PyObject *KeyView_ttl(KeyView *m, PyObject *arg)
{
    db_integer_hit_t hit;
    db_status_t status;
    long key;
    if (!integer_arg(arg, &key) || !view_ready(m)) return NULL;
    status = db_kv_ttl(m->map, key, &hit);
    if (status != DB_OK) return raise_failure(m->connection, status);
    return view_value(&hit);
}

static PyObject *KeyView_deadline(KeyView *m, PyObject *arg)
{
    char deadline[32];
    int found;
    long key;
    db_status_t status;
    if (!integer_arg(arg, &key) || !view_ready(m)) return NULL;
    status = db_kv_deadline(m->map, key, deadline, &found);
    if (status != DB_OK) return raise_failure(m->connection, status);
    if (!found) { Py_INCREF(Missing); return Missing; }
    if (!deadline[0]) Py_RETURN_NONE;
    return PyUnicode_FromString(deadline);
}

static PyObject *KeyView_sweep(KeyView *m, PyObject *args, PyObject *kw)
{
    static char *names[] = {"limit", NULL};
    Py_ssize_t limit = 100;
    size_t deleted;
    db_status_t status;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "|n:sweep", names, &limit)) return NULL;
    if (limit < 0 || limit > DB_INTEGER_MAX) {
        PyErr_SetString(PyExc_ValueError, "limit must be in [0, 2147483647]");
        return NULL;
    }
    if (!view_ready(m)) return NULL;
    status = db_kv_sweep(m->map, (size_t)limit, &deleted);
    if (status != DB_OK) return raise_failure(m->connection, status);
    m->connection->changes = deleted;
    return PyLong_FromSize_t(deleted);
}

static PyObject *KeyView_sweep_range(KeyView *m, PyObject *args, PyObject *kw)
{
    static char *names[] = {"low", "high", "limit", NULL};
    long low, high;
    Py_ssize_t limit = 100;
    size_t deleted;
    db_status_t status;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "ll|n:sweep_range", names, &low, &high, &limit))
        return NULL;
    if (limit < 0 || limit > DB_INTEGER_MAX) {
        PyErr_SetString(PyExc_ValueError, "limit must be in [0, 2147483647]");
        return NULL;
    }
    if (!view_ready(m)) return NULL;
    status = db_kv_sweep_range(m->map, low, high, (size_t)limit, &deleted);
    if (status != DB_OK) return raise_failure(m->connection, status);
    m->connection->changes = deleted;
    return PyLong_FromSize_t(deleted);
}

static PyObject *KeyView_sweep_page(KeyView *m, PyObject *args, PyObject *kw)
{
    static char *names[] = {"low", "high", "limit", "after", NULL};
    long low, high, after = 0;
    Py_ssize_t limit = 100;
    PyObject *cursor = Py_None;
    db_kv_sweep_page_t page;
    db_status_t status;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "ll|nO:sweep_page", names,
                                     &low, &high, &limit, &cursor)) return NULL;
    if (limit < 0 || limit > DB_INTEGER_MAX) {
        PyErr_SetString(PyExc_ValueError, "limit must be in [0, 2147483647]");
        return NULL;
    }
    if ((cursor != Py_None && !integer_arg(cursor, &after)) || !view_ready(m))
        return NULL;
    status = db_kv_sweep_page(m->map, low, high, cursor == Py_None ? NULL : &after,
                              (size_t)limit, &page);
    if (status != DB_OK) return raise_failure(m->connection, status);
    m->connection->changes = page.deleted;
    if (page.has_next)
        return Py_BuildValue("(nnl)", (Py_ssize_t)page.visited, (Py_ssize_t)page.deleted, page.next_after);
    return Py_BuildValue("(nnO)", (Py_ssize_t)page.visited, (Py_ssize_t)page.deleted, Py_None);
}

static PyObject *KeyView_delete(KeyView *m, PyObject *arg)
{
    long key;
    int changed;
    db_status_t status;
    if (!integer_arg(arg, &key) || !view_ready(m)) return NULL;
    status = db_kv_delete(m->map, key, &changed);
    if (status != DB_OK) return raise_failure(m->connection, status);
    m->connection->changes = changed;
    return PyBool_FromLong(changed);
}

static PyObject *KeyView_compare_exchange(KeyView *m, PyObject *args)
{
    long key;
    int changed;
    PyObject *k, *a, *b;
    db_integer_hit_t expected, desired;
    db_status_t status;
    if (!PyArg_ParseTuple(args, "OOO:compare_exchange", &k, &a, &b) || !integer_arg(k, &key)) return NULL;
    if (typed_map(m)) {
        db_kv_value_t want, put;
        PyObject *held_a, *held_b;
        db_type_t type;
        held_b = NULL;
        type = db_kv_value_type(m->map);
        if (!map_arg(type, a, &want, &held_a)) return NULL;
        if (!map_arg(type, b, &put, &held_b) || !view_ready(m)) {
            Py_XDECREF(held_a);
            Py_XDECREF(held_b);
            return NULL;
        }
        status = db_kv_compare_exchange_value(m->map, key, &want, &put, &changed);
        Py_XDECREF(held_a);
        Py_XDECREF(held_b);
        if (status != DB_OK) return raise_failure(m->connection, status);
        m->connection->changes = changed;
        return PyBool_FromLong(changed);
    }
    if (!view_state(a, &expected) || !view_state(b, &desired) || !view_ready(m)) return NULL;
    status = db_kv_compare_exchange(m->map, key, expected, desired, &changed);
    if (status != DB_OK) return raise_failure(m->connection, status);
    m->connection->changes = changed;
    return PyBool_FromLong(changed);
}

/* Form the complete command array before borrowing the engine. A user
 * iterator may close the view. Allocate and populate the Python results
 * before commit so a failed allocation can still abort the batch. */
typedef struct {
    db_kv_op_t *ops;
    db_kv_multi_op_t *multi;
    db_kv_value_op_t *values;
    PyObject *results, *keep;
    size_t changes;
} KeyBatch;

/* An operation tuple: its action, key and seconds, and its values as
 * the Python objects themselves (borrowed). */
typedef struct {
    db_kv_action_t action;
    long key, seconds;
    PyObject *expected, *desired;
} MapOp;

static int parse_op(PyObject *tuple, MapOp *op, Py_ssize_t index)
{
    PyObject *name;
    Py_ssize_t n;
    memset(op, 0, sizeof(*op));
    if (!PyTuple_Check(tuple) || (n = PyTuple_GET_SIZE(tuple)) < 2) goto invalid;
    name = PyTuple_GET_ITEM(tuple, 0);
    if (!PyUnicode_Check(name)) goto invalid;
    if (!integer_arg(PyTuple_GET_ITEM(tuple, 1), &op->key)) return 0;
    if (n == 2 && PyUnicode_CompareWithASCIIString(name, "get") == 0) op->action = DB_KV_GET;
    else if (n == 2 && PyUnicode_CompareWithASCIIString(name, "delete") == 0) op->action = DB_KV_DELETE;
    else if (n == 2 && PyUnicode_CompareWithASCIIString(name, "persist") == 0) op->action = DB_KV_PERSIST;
    else if (n == 2 && PyUnicode_CompareWithASCIIString(name, "delete_expired") == 0)
        op->action = DB_KV_DELETE_EXPIRED;
    else if (n == 3 && PyUnicode_CompareWithASCIIString(name, "expire") == 0) {
        op->action = DB_KV_EXPIRE;
        return integer_arg(PyTuple_GET_ITEM(tuple, 2), &op->seconds);
    } else if (n == 4 && PyUnicode_CompareWithASCIIString(name, "put") == 0) {
        op->action = DB_KV_PUT_TTL;
        if (PyTuple_GET_ITEM(tuple, 2) == Missing) goto invalid;
        op->desired = PyTuple_GET_ITEM(tuple, 2);
        return integer_arg(PyTuple_GET_ITEM(tuple, 3), &op->seconds);
    }
    else if (n == 3 && PyUnicode_CompareWithASCIIString(name, "put") == 0) {
        op->action = DB_KV_PUT;
        if (PyTuple_GET_ITEM(tuple, 2) == Missing) goto invalid;
        op->desired = PyTuple_GET_ITEM(tuple, 2);
    } else if (n == 3 && PyUnicode_CompareWithASCIIString(name, "check") == 0) {
        op->action = DB_KV_CHECK;
        op->expected = PyTuple_GET_ITEM(tuple, 2);
    } else if (n == 4 && PyUnicode_CompareWithASCIIString(name, "compare_exchange") == 0) {
        op->action = DB_KV_COMPARE_EXCHANGE;
        op->expected = PyTuple_GET_ITEM(tuple, 2);
        op->desired = PyTuple_GET_ITEM(tuple, 3);
    } else goto invalid;
    return 1;
invalid:
    PyErr_Format(PyExc_ValueError, "invalid integer map operation at index %zd", index);
    return 0;
}

static int batch_op(PyObject *tuple, db_kv_op_t *op, Py_ssize_t index)
{
    MapOp p;
    if (!parse_op(tuple, &p, index)) return 0;
    op->action = p.action;
    op->key = p.key;
    if (p.action == DB_KV_EXPIRE || p.action == DB_KV_PUT_TTL) op->expected.value = p.seconds;
    if (p.desired && !view_state(p.desired, &op->desired)) return 0;
    return !p.expected || view_state(p.expected, &op->expected);
}

/* The same tuple for a map of any values: what it borrows that it had to
 * make is kept in b->keep until the batch ends. */
static int value_op(KeyBatch *b, PyObject *tuple, db_kv_t *map, db_kv_value_op_t *op, Py_ssize_t index)
{
    MapOp p;
    PyObject *held;
    int ok;
    if (!parse_op(tuple, &p, index)) return 0;
    op->map = map;
    op->action = p.action;
    op->key = p.key;
    op->seconds = p.seconds;
    ok = 1;
    if (p.desired) {
        ok = map_arg(db_kv_value_type(map), p.desired, &op->desired, &held);
        if (held && PyList_Append(b->keep, held) < 0) ok = 0;
        Py_XDECREF(held);
    }
    if (ok && p.expected) {
        ok = map_arg(db_kv_value_type(map), p.expected, &op->expected, &held);
        if (held && PyList_Append(b->keep, held) < 0) ok = 0;
        Py_XDECREF(held);
    }
    return ok;
}

static PyObject *batch_item(db_kv_action_t action, PyObject *value, int changed)
{
    switch (action) {
    case DB_KV_GET: return value;
    case DB_KV_EXPIRE: case DB_KV_PERSIST: case DB_KV_DELETE_EXPIRED:
    case DB_KV_DELETE: case DB_KV_COMPARE_EXCHANGE: return PyBool_FromLong(changed);
    default: Py_RETURN_NONE;
    }
}

static db_status_t batch_result(void *user, size_t i, db_integer_hit_t hit, int changed)
{
    KeyBatch *b = (KeyBatch *)user;
    PyObject *item;
    db_kv_action_t action;
    action = b->multi ? b->multi[i].op.action : b->ops[i].action;
    item = batch_item(action, action == DB_KV_GET ? view_value(&hit) : NULL, changed);
    if (!item) return DB_NOMEM;
    PyList_SET_ITEM(b->results, (Py_ssize_t)i, item);
    b->changes += changed;
    return DB_OK;
}

static db_status_t value_result(void *user, size_t i, const db_kv_value_t *value, int changed)
{
    KeyBatch *b = (KeyBatch *)user;
    PyObject *item;
    db_kv_action_t action;
    action = b->values[i].action;
    item = batch_item(action, action == DB_KV_GET ?
                      map_value(db_kv_value_type(b->values[i].map), value) : NULL, changed);
    if (!item) return DB_NOMEM;
    PyList_SET_ITEM(b->results, (Py_ssize_t)i, item);
    b->changes += changed;
    return DB_OK;
}

static PyObject *KeyView_apply(KeyView *m, PyObject *source)
{
    PyObject *seq, *result;
    KeyBatch b;
    db_status_t status;
    Py_ssize_t i, n;
    size_t failed;
    seq = PySequence_Tuple(source);
    if (!seq) return NULL;
    n = PyTuple_GET_SIZE(seq);
    result = NULL;
    memset(&b, 0, sizeof(b));
    b.results = PyList_New(n);
    b.keep = PyList_New(0);
    if (!b.results || !b.keep) goto done;
    if (typed_map(m)) {
        b.values = (db_kv_value_op_t *)PyMem_Calloc((size_t)n + 1, sizeof(*b.values));
        if (!b.values) { PyErr_NoMemory(); goto done; }
        for (i = 0; i < n; i++)
            if (!value_op(&b, PyTuple_GET_ITEM(seq, i), m->map, b.values+i, i)) goto done;
    } else {
        b.ops = (db_kv_op_t *)PyMem_Calloc((size_t)n, sizeof(*b.ops));
        if (!b.ops) { PyErr_NoMemory(); goto done; }
        for (i = 0; i < n; i++)
            if (!batch_op(PyTuple_GET_ITEM(seq, i), b.ops+i, i)) goto done;
    }
    if (!view_ready(m)) goto done;
    /* The iterable may have closed the view: the values point at it. */
    for (i = 0; b.values && i < n; i++) b.values[i].map = m->map;
    status = b.values ? db_kv_apply_values(m->connection->db, b.values, (size_t)n, value_result, &b, &failed) :
                        db_kv_apply(m->map, b.ops, (size_t)n, batch_result, &b, &failed);
    if (status != DB_OK) {
        if (!PyErr_Occurred()) {
            if (failed == (size_t)n || m->connection->timed_out) raise_failure(m->connection, status);
            else raise_status_at(m->connection->db, status, (Py_ssize_t)failed);
        }
        goto done;
    }
    m->connection->changes = b.changes;
    result = b.results;
    b.results = NULL;
done:
    Py_XDECREF(b.results);
    Py_XDECREF(b.keep);
    PyMem_Free(b.ops);
    PyMem_Free(b.values);
    Py_DECREF(seq);
    return result;
}

static PyObject *Connection_kv_apply(Connection *c, PyObject *source)
{
    PyObject *seq, *entry, *view, *op, *result;
    KeyBatch b;
    db_status_t status;
    Py_ssize_t i, n;
    size_t failed;
    int typed;
    seq = PySequence_Tuple(source);
    if (!seq) return NULL;
    n = PyTuple_GET_SIZE(seq);
    result = NULL;
    memset(&b, 0, sizeof(b));
    b.results = PyList_New(n);
    b.keep = PyList_New(0);
    b.multi = (db_kv_multi_op_t *)PyMem_Calloc((size_t)n, sizeof(*b.multi));
    b.values = (db_kv_value_op_t *)PyMem_Calloc((size_t)n + 1, sizeof(*b.values));
    if (!b.results || !b.keep || !b.multi || !b.values) { PyErr_NoMemory(); goto done; }
    /* The iterable may have executed arbitrary Python before this
     * point. Validate that all maps still belong to this connection. */
    if (check_open(c) < 0) goto done;
    c->changes = 0;
    c->search_valid = 0;
    typed = 0;
    for (i = 0; i < n; i++) {
        entry = PyTuple_GET_ITEM(seq, i);
        if (!PyTuple_Check(entry) || PyTuple_GET_SIZE(entry) != 2) {
            PyErr_Format(PyExc_ValueError, "expected (map, operation) at index %zd", i);
            goto done;
        }
        view = PyTuple_GET_ITEM(entry, 0);
        if (!PyObject_TypeCheck(view, &KeyViewType) || !((KeyView *)view)->map ||
            ((KeyView *)view)->connection != c) {
            PyErr_Format(PyExc_ValueError, "expected an open integer map of this connection at index %zd", i);
            goto done;
        }
        if (typed_map((KeyView *)view)) typed = 1;
    }
    /* With one map of other values, every operation is a value one. */
    for (i = 0; i < n; i++) {
        entry = PyTuple_GET_ITEM(seq, i);
        view = PyTuple_GET_ITEM(entry, 0);
        op = PyTuple_GET_ITEM(entry, 1);
        if (typed ? !value_op(&b, op, ((KeyView *)view)->map, b.values + i, i) :
                    !batch_op(op, &b.multi[i].op, i)) goto done;
    }
    /* json.dumps may have run Python that closed a view. */
    for (i = 0; i < n; i++) {
        view = PyTuple_GET_ITEM(PyTuple_GET_ITEM(seq, i), 0);
        if (!((KeyView *)view)->map) {
            PyErr_Format(PyExc_ValueError, "expected an open integer map of this connection at index %zd", i);
            goto done;
        }
        b.multi[i].map = b.values[i].map = ((KeyView *)view)->map;
    }
    if (check_open(c) < 0) goto done;
    if (!typed) {
        PyMem_Free(b.values);
        b.values = NULL;
    }
    arm_timeout(c);
    status = typed ? db_kv_apply_values(c->db, b.values, (size_t)n, value_result, &b, &failed) :
                     db_kv_apply_multi(c->db, b.multi, (size_t)n, batch_result, &b, &failed);
    if (status != DB_OK) {
        if (!PyErr_Occurred()) {
            if (failed == (size_t)n || c->timed_out) raise_failure(c, status);
            else raise_status_at(c->db, status, (Py_ssize_t)failed);
        }
        goto done;
    }
    c->changes = b.changes;
    result = b.results;
    b.results = NULL;
done:
    Py_XDECREF(b.results);
    Py_XDECREF(b.keep);
    PyMem_Free(b.multi);
    PyMem_Free(b.values);
    Py_DECREF(seq);
    return result;
}

static PyMethodDef KeyView_methods[] = {
    {"scan", (PyCFunction)(void (*)(void))KeyView_scan, METH_VARARGS | METH_KEYWORDS,
     "scan(low=INT_MIN, high=INT_MAX, limit=100, reverse=False, after=None) returns ordered (key, value) pairs."},
    {"delete_range", (PyCFunction)(void (*)(void))KeyView_delete_range, METH_VARARGS | METH_KEYWORDS,
     "delete_range(low, high, limit=None, reverse=False) deletes an inclusive key interval and returns the count."},
    {"apply", (PyCFunction)KeyView_apply, METH_O,
     "apply(operations) atomically runs an ordered iterable of operation tuples."},
    {"get", (PyCFunction)KeyView_get, METH_O, "get(key) returns an integer, None, or dsadb.MISSING."},
    {"get_many", (PyCFunction)KeyView_many, METH_O, "get_many(keys) preserves input order and duplicates."},
    {"put", (PyCFunction)(void (*)(void))KeyView_put, METH_VARARGS | METH_KEYWORDS,
     "put(key, value, ttl=None) replaces the value and optional TTL in seconds."},
    {"expire", (PyCFunction)KeyView_expire, METH_VARARGS, "expire(key, seconds) sets a live key's TTL."},
    {"persist", (PyCFunction)KeyView_persist, METH_O, "persist(key) clears a live deadline."},
    {"ttl", (PyCFunction)KeyView_ttl, METH_O, "ttl(key) returns seconds remaining rounded up, None or MISSING."},
    {"deadline", (PyCFunction)KeyView_deadline, METH_O, "deadline(key) returns UTC text, None or MISSING."},
    {"sweep", (PyCFunction)(void (*)(void))KeyView_sweep, METH_VARARGS | METH_KEYWORDS,
     "sweep(limit=100) physically removes expired rows in deadline and key order."},
    {"sweep_range", (PyCFunction)(void (*)(void))KeyView_sweep_range, METH_VARARGS | METH_KEYWORDS,
     "sweep_range(low, high, limit=100) physically removes expired rows inside an inclusive key interval."},
    {"sweep_page", (PyCFunction)(void (*)(void))KeyView_sweep_page, METH_VARARGS | METH_KEYWORDS,
     "sweep_page(low, high, limit=100, after=None) returns (visited, deleted, next_after) in key order."},
    {"delete", (PyCFunction)KeyView_delete, METH_O, "delete(key) returns whether a row was removed."},
    {"compare_exchange", (PyCFunction)KeyView_compare_exchange, METH_VARARGS,
     "compare_exchange(key, expected, desired) matches integers, None or dsadb.MISSING."},
    {"close", (PyCFunction)KeyView_close, METH_NOARGS, "Release cached key access plans."},
    {NULL, NULL, 0, NULL}
};

#include "vector_methods.inc"

static PyObject *Connection_close(Connection *c, PyObject *unused)
{
    db_status_t status;
    (void)unused;
    if (c->graph_busy) return raise_module("55000", "graph query in progress");
    if (c->pool) return raise_module("55000", "close the connection's pool first");
    if (!c->db) Py_RETURN_NONE;
    while (c->views) unlink_view(c->views);
    while (c->vector_indexes) unlink_vector_index(c->vector_indexes);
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

static PyObject *save_snapshot(Connection *c, PyObject *args, int indexed)
{
    PyObject *path;
    db_status_t status;
    if (!PyArg_ParseTuple(args, indexed ? "O&:save_indexed" : "O&:save",
                          PyUnicode_FSConverter, &path)) return NULL;
    if (check_open(c) < 0) { Py_DECREF(path); return NULL; }
    clear_cache(c);
    status = indexed ? db_save_indexed_snapshot(c->db, PyBytes_AS_STRING(path)) :
                       db_save_snapshot(c->db, PyBytes_AS_STRING(path));
    Py_DECREF(path);
    if (status != DB_OK) return raise_status(c->db, status);
    Py_RETURN_NONE;
}

static PyObject *Connection_save(Connection *c, PyObject *args)
{
    return save_snapshot(c, args, 0);
}

static PyObject *Connection_save_indexed(Connection *c, PyObject *args)
{
    return save_snapshot(c, args, 1);
}

static PyObject *Connection_get_indexed_stats(Connection *c, void *closure)
{
    db_indexed_stats_t stats;
    (void)closure;
    if (check_open(c) < 0) return NULL;
    db_indexed_stats(c->db, &stats);
    return Py_BuildValue("{s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k}",
        "data_pages", stats.data_pages, "index_pages", stats.index_pages,
        "height", stats.height, "entries", stats.entries,
        "data_reads", stats.data_reads, "index_reads", stats.index_reads,
        "key_probes", stats.key_probes, "id_probes", stats.id_probes);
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

/* A key given as str (its UTF-8 bytes) or bytes: 1, 0 with no key
 * (None), -1 with an exception set. */
static int key_bytes(PyObject *key, const char **bytes, Py_ssize_t *size)
{
    *bytes = NULL;
    *size = 0;
    if (!key || key == Py_None) return 0;
    if (PyUnicode_Check(key)) {
        *bytes = PyUnicode_AsUTF8AndSize(key, size);
        if (!*bytes) return -1;
    } else if (PyBytes_Check(key)) {
        if (PyBytes_AsStringAndSize(key, (char **)bytes, size) < 0) return -1;
    } else {
        PyErr_SetString(PyExc_TypeError, "a key is str or bytes");
        return -1;
    }
    if (!*size) {
        PyErr_SetString(PyExc_ValueError, "a key has at least one byte");
        return -1;
    }
    return 1;
}

static PyObject *Connection_rekey(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"key", "iterations", NULL};
    PyObject *key;
    unsigned long iterations;
    const char *bytes;
    Py_ssize_t size;
    db_status_t status;
    iterations = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|k:rekey", names, &key, &iterations)) return NULL;
    if (check_open(c) < 0) return NULL;
    if (key_bytes(key, &bytes, &size) <= 0) {
        if (!PyErr_Occurred()) PyErr_SetString(PyExc_ValueError, "rekey needs a key");
        return NULL;
    }
    status = db_rekey(c->db, bytes, (size_t)size, iterations);
    if (status != DB_OK) return raise_status(c->db, status);
    Py_RETURN_NONE;
}

static PyObject *Connection_backup(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"directory", "key", "plain", "iterations", "compression", NULL};
    const char *directory, *bytes, *compression;
    PyObject *key;
    int plain, has;
    unsigned long iterations;
    Py_ssize_t size;
    db_config_t target;
    db_status_t status;
    key = NULL;
    plain = 0;
    iterations = 0;
    compression = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "s|$Opkz:backup", names, &directory, &key, &plain, &iterations,
                                     &compression))
        return NULL;
    if (check_open(c) < 0) return NULL;
    has = key_bytes(key, &bytes, &size);
    if (has < 0) return NULL;
    if (has && plain) {
        PyErr_SetString(PyExc_ValueError, "choose key or plain");
        return NULL;
    }
    if (compression && strcmp(compression, "lz4") && strcmp(compression, "off")) {
        PyErr_SetString(PyExc_ValueError, "compression is 'lz4' or 'off'");
        return NULL;
    }
    if (compression && !has && !plain && db_encrypted(c->db)) {
        PyErr_SetString(PyExc_ValueError, "an encrypted store's copy with other compression needs key= or plain=True");
        return NULL;
    }
    db_config_init(&target);
    target.encryption_key = has ? bytes : NULL;
    target.encryption_key_size = has ? (size_t)size : 0;
    target.encryption_iterations = iterations;
    target.page_compression = compression ? !strcmp(compression, "lz4") : db_compressed(c->db);
    status = has || plain || compression ? db_backup_as(c->db, directory, &target) : db_backup(c->db, directory);
    if (status != DB_OK) return raise_status(c->db, status);
    Py_RETURN_NONE;
}

static PyObject *Connection_archive(Connection *c, PyObject *args)
{
    const char *directory;
    db_status_t status;
    directory = NULL;
    if (!PyArg_ParseTuple(args, "z:archive", &directory)) return NULL;
    if (check_open(c) < 0) return NULL;
    status = db_set_archive(c->db, directory);
    if (status != DB_OK) return raise_status(c->db, status);
    Py_RETURN_NONE;
}

static PyObject *Connection_recover(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"archive", "time", "serial", "inclusive", "key", NULL};
    const char *archive, *time, *bytes;
    unsigned long serial, applied;
    int inclusive, has;
    PyObject *key;
    Py_ssize_t size;
    db_status_t status;
    time = NULL;
    serial = 0;
    inclusive = 1;
    key = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "s|$zkpO:recover", names, &archive, &time, &serial, &inclusive,
                                     &key))
        return NULL;
    if (check_open(c) < 0) return NULL;
    if (time && serial) {
        PyErr_SetString(PyExc_ValueError, "choose time or serial");
        return NULL;
    }
    has = key_bytes(key, &bytes, &size);
    if (has < 0) return NULL;
    applied = 0;
    status = db_recover_with_key(c->db, archive, has ? bytes : NULL, has ? (size_t)size : 0, time, serial, inclusive,
                                 &applied);
    if (status != DB_OK) return raise_status(c->db, status);
    return PyLong_FromUnsignedLong(applied);
}

static PyObject *Connection_get_identity(Connection *c, void *closure)
{
    (void)closure;
    if (check_open(c) < 0) return NULL;
    return PyUnicode_FromString(db_identity(c->db));
}

static PyObject *Connection_get_encrypted(Connection *c, void *closure)
{
    (void)closure;
    if (check_open(c) < 0) return NULL;
    return PyBool_FromLong(db_encrypted(c->db));
}

static PyObject *Connection_get_compressed(Connection *c, void *closure)
{
    (void)closure;
    if (check_open(c) < 0) return NULL;
    return PyBool_FromLong(db_compressed(c->db));
}

static PyObject *Connection_vacuum_indexed(Connection *c, PyObject *unused)
{
    db_status_t status;
    (void)unused;
    if (check_open(c) < 0) return NULL;
    clear_cache(c);
    status = db_vacuum_indexed(c->db);
    if (status != DB_OK) return raise_status(c->db, status);
    Py_RETURN_NONE;
}

static PyObject *Connection_get_memory_stats(Connection *c, void *closure)
{
    db_memory_stats_t m;
    (void)closure;
    if (check_open(c) < 0) return NULL;
    db_memory_stats(c->db, &m);
    return Py_BuildValue("{s:K,s:K,s:K}", "used", (unsigned long long)m.used,
        "peak", (unsigned long long)m.peak, "limit", (unsigned long long)m.limit);
}

static PyObject *Connection_get_live_view_stats(Connection *c, void *closure)
{
    db_live_view_stats_t v;
    (void)closure;
    if (check_open(c) < 0) return NULL;
    if (!db_live_view_stats(c->db, &v)) Py_RETURN_NONE;
    return Py_BuildValue("{s:O,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:d}",
        "reader", v.reader ? Py_True : Py_False, "serial", v.serial,
        "epoch", v.epoch, "wal_pages", v.wal_pages, "mapped_pages", v.mapped_pages,
        "checkpoints", v.checkpoints, "deferred", v.deferred, "generation", v.generation,
        "compactions", v.compactions, "compaction_ms", v.compaction_ms);
}

static PyObject *Connection_get_compaction_stats(Connection *c, void *closure)
{
    db_compaction_stats_t v;
    (void)closure;
    if (check_open(c) < 0) return NULL;
    if (!db_compaction_stats(c->db, &v)) Py_RETURN_NONE;
    return Py_BuildValue("{s:k,s:k,s:k,s:k,s:i,s:d,s:d,s:d,s:s,s:k}", "started", v.started, "finished", v.finished,
        "abandoned", v.abandoned, "segments", v.segments, "running", v.running, "start_ms", v.start_ms,
        "last_ms", v.last_ms, "stall_ms", v.stall_ms, "abandoned_why", v.abandoned_why, "replayed", v.replayed);
}

static PyObject *Connection_get_paged_spill_stats(Connection *c, void *closure)
{
    db_paged_spill_stats_t stats;
    (void)closure;
    if (check_open(c) < 0) return NULL;
    if (!db_paged_spill_stats(c->db, &stats)) Py_RETURN_NONE;
    return Py_BuildValue("{s:k,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:k,s:k}", "files", stats.files,
        "file_limit", (unsigned long long)stats.file_limit,
        "memory_threshold", (unsigned long long)stats.memory_threshold,
        "active_bytes", (unsigned long long)stats.active_bytes,
        "peak_bytes", (unsigned long long)stats.peak_bytes,
        "bytes_read", (unsigned long long)stats.bytes_read,
        "bytes_written", (unsigned long long)stats.bytes_written,
        "undo_memory", (unsigned long long)stats.undo_memory,
        "undo_pages", stats.undo_pages, "undo_peak_pages", stats.undo_peak_pages);
}

static PyObject *Connection_get_paged_write_stats(Connection *c, void *closure)
{
    db_paged_write_stats_t stats;
    (void)closure;
    if (check_open(c) < 0) return NULL;
    if (!db_paged_write_stats(c->db, &stats)) Py_RETURN_NONE;
    return Py_BuildValue("{s:k,s:k,s:k,s:k,s:k,s:k,s:k}", "commits", stats.commits,
        "records", stats.records, "inserts", stats.inserts, "updates", stats.updates,
        "deletes", stats.deletes, "pending_records", stats.pending_records,
        "pending_bytes", (unsigned long)stats.pending_bytes);
}

static PyObject *Connection_get_live_index_stats(Connection *c, void *closure)
{
    db_live_index_stats_t stats;
    (void)closure;
    if (check_open(c) < 0) return NULL;
    if (!db_live_index_stats(c->db, &stats)) Py_RETURN_NONE;
    return Py_BuildValue("{s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k}",
        "base_serial", stats.base_serial, "base_pages", stats.base_pages,
        "tail_segments", stats.tail_segments, "inserts", stats.inserts,
        "updates", stats.updates, "deletes", stats.deletes,
        "changed_slots", stats.changed_slots, "changed_blocks", stats.changed_blocks);
}

static PyObject *Connection_get_live_tail_stats(Connection *c, void *closure)
{
    db_live_tail_stats_t stats;
    (void)closure;
    if (check_open(c) < 0) return NULL;
    if (!db_live_tail_stats(c->db, &stats)) Py_RETURN_NONE;
    return Py_BuildValue("{s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k}", "memory_slots",
        stats.memory_slots, "page_slots", stats.page_slots, "page_keys", stats.page_keys, "moves", stats.moves,
        "pages", stats.pages, "codes", stats.codes, "codes_dropped", stats.codes_dropped,
        "runs", stats.runs, "run_slots", stats.run_slots, "flushes", stats.flushes, "merges", stats.merges,
        "merging", stats.merging, "flushing", stats.flushing, "failures", stats.failures);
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

#include "graph_methods.inc"

/* ---- many threads, one database: Connection.pool (db_pool_open) ---------
 * A Pool keeps copies of the connection's live database; each thread runs
 * its statements in a PoolSession of its own, the GIL let go while they
 * run, so that the copies answer several threads' reads and writes at
 * once. While the pool is open the connection runs nothing itself. */
typedef struct {
    PyObject_HEAD
    Connection *connection;
    db_pool_t *pool;
    PyObject *sessions;            /* Its PoolSessions, closed with it. */
} Pool;

typedef struct {
    PyObject_HEAD
    Pool *pool;
    db_pool_session_t *session;
    int busy;                      /* A statement of it runs (on some thread). */
} PoolSession;

static PyTypeObject PoolType;
static PyTypeObject PoolSessionType;

typedef struct {
    PyObject *params;
    PyObject *rows;
    int failed;                    /* A callback raised: the exception is set. */
} pool_call_t;

/* Its parameters, from a sequence or a dict, the GIL taken. */
static int pool_bind(void *user, db_stmt_t *stmt)
{
    pool_call_t *call;
    PyGILState_STATE gil;
    size_t n, i;
    int rc;
    call = (pool_call_t *)user;
    if (call->failed) return 1;
    if (!call->params || call->params == Py_None) return 0;
    gil = PyGILState_Ensure();
    rc = 0;
    n = db_parameter_count(stmt);
    if (PyDict_Check(call->params)) {
        for (i = 0; i < n && !rc; i++) {
            const char *name;
            PyObject *value;
            name = db_parameter_name(stmt, i + 1);
            value = name ? PyDict_GetItemString(call->params, name) : NULL;
            if (!value) {
                raise_module("07001", name ? "a $name parameter without a value" :
                                             "a ? parameter takes its value from a sequence, not a dict");
                rc = 1;
            } else if (bind_one(stmt, i + 1, value, NULL) < 0) rc = 1;
        }
    } else {
        PyObject *seq;
        seq = PySequence_Fast(call->params, "parameters must be a sequence");
        if (!seq) rc = 1;
        else if ((size_t)PySequence_Fast_GET_SIZE(seq) != n) {
            char message[96];
            sprintf(message, "expected %lu parameters, got %ld", (unsigned long)n, (long)PySequence_Fast_GET_SIZE(seq));
            raise_module("07001", message);
            rc = 1;
        }
        for (i = 0; seq && !rc && i < n; i++)
            if (bind_one(stmt, i + 1, PySequence_Fast_GET_ITEM(seq, i), NULL) < 0) rc = 1;
        Py_XDECREF(seq);
    }
    if (rc) call->failed = 1;
    PyGILState_Release(gil);
    return rc;
}

/* A batch of its rows as tuples, the GIL taken. */
static int pool_rows(void *user, db_stmt_t *stmt, const db_batch_t *batch)
{
    pool_call_t *call;
    PyGILState_STATE gil;
    size_t r, k;
    int rc;
    (void)stmt;
    call = (pool_call_t *)user;
    gil = PyGILState_Ensure();
    rc = 0;
    for (r = 0; r < batch->row_count && !rc; r++) {
        PyObject *row;
        row = PyTuple_New((Py_ssize_t)batch->column_count);
        if (!row) rc = 1;
        for (k = 0; row && k < batch->column_count; k++) {
            PyObject *value;
            value = cell(&batch->columns[k], r);
            if (!value) {
                rc = 1;
                break;
            }
            PyTuple_SET_ITEM(row, (Py_ssize_t)k, value);
        }
        if (row && !rc && PyList_Append(call->rows, row) < 0) rc = 1;
        Py_XDECREF(row);
    }
    if (rc) call->failed = 1;
    PyGILState_Release(gil);
    return rc;
}

static PyObject *raise_pool_error(const db_error_t *e, db_status_t status)
{
    PyObject *exc, *value;
    exc = PyObject_CallFunction(DsadbError, "s", e->message[0] ? e->message : db_status_name(status));
    if (!exc) return NULL;
    value = PyLong_FromLong((long)(e->code ? e->code : status));
    if (value) { PyObject_SetAttrString(exc, "code", value); Py_DECREF(value); }
    value = PyUnicode_FromString(db_status_name(e->code ? e->code : status));
    if (value) { PyObject_SetAttrString(exc, "status", value); Py_DECREF(value); }
    value = PyUnicode_FromString(e->sqlstate[0] ? e->sqlstate : db_status_sqlstate(status));
    if (value) { PyObject_SetAttrString(exc, "sqlstate", value); Py_DECREF(value); }
    PyErr_SetObject(DsadbError, exc);
    Py_DECREF(exc);
    return NULL;
}

static PyObject *PoolSession_execute(PoolSession *s, PyObject *args)
{
    PyObject *sql, *params;
    const char *text;
    pool_call_t call;
    db_error_t error;
    db_status_t status;
    params = NULL;
    if (!PyArg_ParseTuple(args, "U|O:execute", &sql, &params)) return NULL;
    if (!s->session) return raise_module("08003", "the pool session is closed");
    if (s->busy) return raise_module("55000", "the pool session runs a statement on another thread");
    text = PyUnicode_AsUTF8(sql);
    if (!text) return NULL;
    call.params = params;
    call.failed = 0;
    call.rows = PyList_New(0);
    if (!call.rows) return NULL;
    s->busy = 1;
    Py_BEGIN_ALLOW_THREADS
    status = db_pool_run(s->session, text, pool_bind, pool_rows, &call, &error);
    Py_END_ALLOW_THREADS
    s->busy = 0;
    if (call.failed) {
        Py_DECREF(call.rows);
        return NULL;
    }
    if (status != DB_OK) {
        Py_DECREF(call.rows);
        return raise_pool_error(&error, status);
    }
    return call.rows;
}

static void pool_session_end(PoolSession *s)
{
    if (!s->session) return;
    Py_BEGIN_ALLOW_THREADS
    db_pool_session_close(s->session);
    Py_END_ALLOW_THREADS
    s->session = NULL;
}

static PyObject *PoolSession_close(PoolSession *s, PyObject *unused)
{
    (void)unused;
    if (s->busy) return raise_module("55000", "the pool session runs a statement on another thread");
    pool_session_end(s);
    Py_RETURN_NONE;
}

static void PoolSession_dealloc(PoolSession *s)
{
    if (!s->busy) pool_session_end(s);
    Py_XDECREF(s->pool);
    Py_TYPE(s)->tp_free((PyObject *)s);
}

static PyMethodDef PoolSession_methods[] = {
    {"execute", (PyCFunction)PoolSession_execute, METH_VARARGS,
     "execute(sql, params=None)\nRun one statement in the session, on a copy when it can: its rows as a list of "
     "tuples. Other threads' sessions run theirs meanwhile."},
    {"close", (PyCFunction)PoolSession_close, METH_NOARGS, "End the session (rolling back an open block)."},
    {NULL, NULL, 0, NULL}
};

static PyObject *Pool_session(Pool *p, PyObject *unused)
{
    PoolSession *s;
    db_status_t status;
    (void)unused;
    if (!p->pool) return raise_module("08003", "the pool is closed");
    s = PyObject_New(PoolSession, &PoolSessionType);
    if (!s) return NULL;
    s->pool = p;
    Py_INCREF(p);
    s->session = NULL;
    s->busy = 0;
    Py_BEGIN_ALLOW_THREADS
    status = db_pool_session_open(p->pool, &s->session);
    Py_END_ALLOW_THREADS
    if (status != DB_OK) {
        Py_DECREF(s);
        return raise_module("53200", "cannot open a pool session");
    }
    if (PyList_Append(p->sessions, (PyObject *)s) < 0) {
        Py_DECREF(s);
        return NULL;
    }
    return (PyObject *)s;
}

static int pool_end(Pool *p)
{
    Py_ssize_t i;
    if (!p->pool) return 0;
    for (i = 0; p->sessions && i < PyList_GET_SIZE(p->sessions); i++)
        if (((PoolSession *)PyList_GET_ITEM(p->sessions, i))->busy) {
            raise_module("55000", "a pool session runs a statement on another thread");
            return -1;
        }
    for (i = 0; p->sessions && i < PyList_GET_SIZE(p->sessions); i++)
        pool_session_end((PoolSession *)PyList_GET_ITEM(p->sessions, i));
    Py_BEGIN_ALLOW_THREADS
    db_pool_close(p->pool);
    Py_END_ALLOW_THREADS
    p->pool = NULL;
    if (p->connection) p->connection->pool = NULL;
    return 0;
}

static PyObject *Pool_close(Pool *p, PyObject *unused)
{
    (void)unused;
    if (pool_end(p) < 0) return NULL;
    Py_RETURN_NONE;
}

static PyObject *Pool_stats(Pool *p, PyObject *unused)
{
    db_pool_stats_t stats;
    (void)unused;
    if (!p->pool) return raise_module("08003", "the pool is closed");
    db_pool_stats(p->pool, &stats);
    return Py_BuildValue("{s:k,s:k,s:k,s:k,s:k,s:k}", "copies", stats.copies, "reads", stats.reads,
                         "applied", stats.applied, "rerun", stats.rerun, "database", stats.database,
                         "waits", stats.waits);
}

static void Pool_dealloc(Pool *p)
{
    if (pool_end(p) < 0) PyErr_Clear();
    Py_XDECREF(p->sessions);
    Py_XDECREF(p->connection);
    Py_TYPE(p)->tp_free((PyObject *)p);
}

static PyMethodDef Pool_methods[] = {
    {"session", (PyCFunction)Pool_session, METH_NOARGS, "A session for one thread's statements."},
    {"stats", (PyCFunction)Pool_stats, METH_NOARGS,
     "What ran where: copies, reads, applied, rerun, database, waits."},
    {"close", (PyCFunction)Pool_close, METH_NOARGS,
     "Close the pool and its sessions; the connection is the program's again."},
    {NULL, NULL, 0, NULL}
};

static PyObject *Connection_pool(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"copies", NULL};
    int copies;
    Pool *p;
    db_status_t status;
    copies = 2;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|i:pool", names, &copies)) return NULL;
    if (check_open(c) < 0) return NULL;
    p = PyObject_New(Pool, &PoolType);
    if (!p) return NULL;
    p->pool = NULL;
    p->connection = c;
    Py_INCREF(c);
    p->sessions = PyList_New(0);
    if (!p->sessions) {
        Py_DECREF(p);
        return NULL;
    }
    clear_cache(c);
    Py_BEGIN_ALLOW_THREADS
    status = db_pool_open(c->db, copies, &p->pool);
    Py_END_ALLOW_THREADS
    if (status != DB_OK) {
        raise_status(c->db, status);
        Py_DECREF(p);
        return NULL;
    }
    c->pool = (PyObject *)p;
    return (PyObject *)p;
}

static PyMethodDef Connection_methods[] = {
    {"graph_topology", (PyCFunction)(void (*)(void))api_graph_topology, METH_VARARGS | METH_KEYWORDS,
     "graph_topology(sql, params=(), max_rows=None, closures=None) -> (layers, blocked, cycle_or_None)"},
    {"graph_components", (PyCFunction)(void (*)(void))api_graph_components, METH_VARARGS | METH_KEYWORDS,
     "Return sorted (vertex, component minimum) pairs."},
    {"graph_component_sizes", (PyCFunction)(void (*)(void))api_graph_component_sizes, METH_VARARGS | METH_KEYWORDS,
     "Return sorted (component minimum, size) pairs."},
    {"graph_component_count", (PyCFunction)(void (*)(void))api_graph_component_count, METH_VARARGS | METH_KEYWORDS,
     "Count visible components."},
    {"graph_nearest_sources", (PyCFunction)(void (*)(void))api_graph_nearest_sources, METH_VARARGS | METH_KEYWORDS,
     "Return (vertex, source, cost, hops) for reachable vertices or per target."},
    {"graph_nearest_paths", (PyCFunction)(void (*)(void))api_graph_nearest_paths, METH_VARARGS | METH_KEYWORDS,
     "Return (cost, alternating ID tuple) from a nearest source or None per target."},
    {"graph_nearest_two_sources", (PyCFunction)(void (*)(void))api_graph_nearest_two_sources, METH_VARARGS | METH_KEYWORDS,
     "Return primary and optional backup labels from distinct sources."},
    {"graph_nearest_two_paths", (PyCFunction)(void (*)(void))api_graph_nearest_two_paths, METH_VARARGS | METH_KEYWORDS,
     "Return primary and optional backup routes from distinct sources."},
    {"graph_closure_impacts", (PyCFunction)(void (*)(void))api_graph_closure_impacts, METH_VARARGS | METH_KEYWORDS,
     "Return baseline counts, work and independent closure impacts in candidate order."},
    {"graph_compare_sources", (PyCFunction)(void (*)(void))api_graph_compare_sources, METH_VARARGS | METH_KEYWORDS,
     "Return pairs of nearest source labels before and after closures."},
    {"graph_compare_paths", (PyCFunction)(void (*)(void))api_graph_compare_paths, METH_VARARGS | METH_KEYWORDS,
     "Return pairs of routes before and after closures."},
    {"graph_compare_two_sources", (PyCFunction)(void (*)(void))api_graph_compare_two_sources, METH_VARARGS | METH_KEYWORDS,
     "Compare primary and backup labels across closures."},
    {"graph_compare_two_paths", (PyCFunction)(void (*)(void))api_graph_compare_two_paths, METH_VARARGS | METH_KEYWORDS,
     "Compare primary and backup routes across closures."},
    {"graph_weighted_paths", (PyCFunction)(void (*)(void))api_graph_weighted_paths, METH_VARARGS | METH_KEYWORDS,
     "Return (cost, alternating ID tuple) or None per pair."},
    {"graph_costs_from", (PyCFunction)(void (*)(void))api_graph_costs_from, METH_VARARGS | METH_KEYWORDS,
     "Return sorted (vertex, cost) pairs for reachable vertices."},
    {"graph_weighted_costs", (PyCFunction)(void (*)(void))api_graph_weighted_costs, METH_VARARGS | METH_KEYWORDS,
     "Return exact minimum costs or None per pair."},
    {"graph_connected", (PyCFunction)(void (*)(void))api_graph_connected, METH_VARARGS | METH_KEYWORDS,
     "Return True, False or None per vertex pair."},
    {"graph_distances", (PyCFunction)(void (*)(void))Connection_graph_distances, METH_VARARGS | METH_KEYWORDS,
     "graph_distances(sql, pairs, direction='out', max_hops=None, params=()) -> list of hop counts or None"},
    {"graph_shortest_paths", (PyCFunction)(void (*)(void))Connection_graph_shortest_paths, METH_VARARGS | METH_KEYWORDS,
     "graph_shortest_paths(sql, pairs, direction='out', max_hops=None, params=()) -> list of tuples or None"},
    {"graph_shortest_path", (PyCFunction)(void (*)(void))Connection_graph_shortest_path, METH_VARARGS | METH_KEYWORDS,
     "graph_shortest_path(sql, start, target, direction='out', max_hops=None, params=()) -> tuple or None"},
    {"graph_definition", (PyCFunction)(void (*)(void))Connection_graph_definition,
     METH_VARARGS | METH_KEYWORDS, "graph_definition(name) -> dict of copied vertex and edge mappings"},
    {"graph_named_shortest_path", (PyCFunction)(void (*)(void))Connection_graph_named_shortest_path,
     METH_VARARGS | METH_KEYWORDS,
     "graph_named_shortest_path(name, start, target, direction='out', max_hops=None) -> tuple or None"},
    {"kv", (PyCFunction)(void (*)(void))Connection_kv, METH_VARARGS | METH_KEYWORDS,
     "kv(table, key, value, expiry=None) opens an integer map with an optional UTC deadline column."},
    {"kv_apply", (PyCFunction)Connection_kv_apply, METH_O,
     "kv_apply(items) atomically applies (map, operation) pairs in input order."},
    {"vector_index", (PyCFunction)(void (*)(void))Connection_vector_index, METH_VARARGS | METH_KEYWORDS,
     "vector_index(sql, dimensions, max_rows, *, params=(), signature_bits=10) -> VectorIndex."},
    {"lookup_integers", (PyCFunction)Connection_lookup_integers, METH_VARARGS,
     "lookup_integers(sql, keys) returns (found, integer_or_None) pairs in input order."},
    {"execute", (PyCFunction)Connection_execute, METH_VARARGS,
     "execute(sql, params=()) -> list of tuples"},
#ifdef DB_ARROW
    {"arrow", (PyCFunction)(void (*)(void))Connection_arrow, METH_VARARGS | METH_KEYWORDS,
     "arrow(sql, params=(), chunk_rows=0) -> an object with __arrow_c_stream__ (pyarrow.table, polars, DuckDB)."},
    {"import_arrow", (PyCFunction)(void (*)(void))Connection_import_arrow, METH_VARARGS | METH_KEYWORDS,
     "import_arrow(table, data, create=False) -> rows: an Arrow stream's rows into a table, all or none."},
#endif
    {"results", (PyCFunction)Connection_results, METH_VARARGS,
     "Run one statement and return each of its results as a list of rows: a CALL's OUT parameters' "
     "row first, if it has OUT parameters, then the result sets its procedure returns."},
    {"executemany", (PyCFunction)Connection_executemany, METH_VARARGS,
     "executemany(sql, sequence_of_params)"},
    {"close", (PyCFunction)Connection_close, METH_NOARGS, "Finalize statements and close."},
    {"pool", (PyCFunction)(void (*)(void))Connection_pool, METH_VARARGS | METH_KEYWORDS,
     "pool(copies=2)\nCopies of the live database for many threads' statements at once (Pool)."},
    {"save", (PyCFunction)Connection_save, METH_VARARGS, "Write a snapshot file of the database."},
    {"save_indexed", (PyCFunction)Connection_save_indexed, METH_VARARGS,
     "Write an immutable snapshot with a paged B+ tree."},
    {"dump", (PyCFunction)Connection_dump, METH_NOARGS, "The database as SQL that makes it again."},
    {"vacuum_indexed", (PyCFunction)Connection_vacuum_indexed, METH_NOARGS,
     "Compact a live store and publish a B+ tree for paged readers."},
    {"rekey", (PyCFunction)(void (*)(void))Connection_rekey, METH_VARARGS | METH_KEYWORDS,
     "rekey(key, iterations=0): an encrypted store's new key (str or bytes); no page is rewritten."},
    {"archive", (PyCFunction)Connection_archive, METH_VARARGS,
     "archive(directory): keep every change from now on in an archive directory (None stops)."},
    {"recover", (PyCFunction)(void (*)(void))Connection_recover, METH_VARARGS | METH_KEYWORDS,
     "recover(archive, *, time=None, serial=0, inclusive=True, key=None): an archive's later changes applied; "
     "their count. key: the archiving store's, for an archive it sealed."},
    {"backup", (PyCFunction)(void (*)(void))Connection_backup, METH_VARARGS | METH_KEYWORDS,
     "backup(directory, *, key=None, plain=False, iterations=0, compression=None): a base backup, sealed and "
     "compressed as the store is, or under a key of its own, plain, compressed ('lz4') or not ('off')."},
    {"integrity_check", (PyCFunction)Connection_integrity_check, METH_NOARGS,
     "Raise unless the stored rows, keys and indexes are consistent."},
    {"set_clock", (PyCFunction)Connection_set_clock, METH_VARARGS,
     "set_clock('YYYY-MM-DD HH:MM:SS[.ffffff]' or None)"},
    {"__enter__", (PyCFunction)Connection_enter, METH_NOARGS, NULL},
    {"__exit__", (PyCFunction)Connection_exit, METH_VARARGS, NULL},
    {NULL, NULL, 0, NULL}
};

static PyObject *Connection_get_search_stats(Connection *c, void *closure)
{
    static const db_search_stats_t empty = {0};
    static const char *const sources[] = {NULL, "range", "in", "text", "point", "period"};
    const db_search_stats_t *s = c->search_valid ? &c->search : &empty;
    const char *source;
    (void)closure;
    source = s->budget_source > 0 && s->budget_source <= DB_SOURCE_PERIOD ? sources[s->budget_source] : NULL;
    return Py_BuildValue("{s:n,s:n,s:n,s:n,s:O,s:n,s:n,s:n,s:n,s:n,s:O,s:O,s:O,s:z,s:n,s:n,s:n,s:n,s:O}",
        "heap_bytes", (Py_ssize_t)s->heap_bytes,
        "spatial_builds", (Py_ssize_t)s->spatial_builds,
        "spatial_delta", (Py_ssize_t)s->spatial_delta,
        "spatial_candidates", (Py_ssize_t)s->spatial_candidates,
        "spatial_used", s->spatial_used ? Py_True : Py_False,
        "text_candidates", (Py_ssize_t)s->text_candidates,
        "range_candidates", (Py_ssize_t)s->range_candidates,
        "candidates", (Py_ssize_t)s->candidates,
        "distance_calls", (Py_ssize_t)s->distance_calls,
        "score_reuses", (Py_ssize_t)s->score_reuses,
        "text_used", s->text_used ? Py_True : Py_False,
        "range_used", s->range_used ? Py_True : Py_False,
        "redacted", s->redacted ? Py_True : Py_False,
        "budget_source", source,
        "budget_rows", (Py_ssize_t)s->budget_rows,
        "period_candidates", (Py_ssize_t)s->period_candidates,
        "period_builds", (Py_ssize_t)s->period_builds,
        "period_delta", (Py_ssize_t)s->period_delta,
        "period_used", s->period_used ? Py_True : Py_False);
}

static PyGetSetDef Connection_getset[] = {
    {"live_view_stats", (getter)Connection_get_live_view_stats, NULL, "Paged view serial and WAL counters or None.", NULL},
    {"compaction_stats", (getter)Connection_get_compaction_stats, NULL,
     "Background compactions started, finished and given up, or None without a live store.", NULL},
    {"memory_stats", (getter)Connection_get_memory_stats, NULL, "Tracked memory used, peak and limit.", NULL},
    {"encrypted", (getter)Connection_get_encrypted, NULL, "Whether the live store is encrypted.", NULL},
    {"identity", (getter)Connection_get_identity, NULL, "The history the database's changes belong to.", NULL},
    {"compressed", (getter)Connection_get_compressed, NULL, "Whether the live store's pages are compressed.", NULL},
    {"paged_spill_stats", (getter)Connection_get_paged_spill_stats, NULL, "Private transaction I/O or None.", NULL},
    {"paged_write_stats", (getter)Connection_get_paged_write_stats, NULL, "Paged write counters or None.", NULL},
    {"live_index_stats", (getter)Connection_get_live_index_stats, NULL, "Live index replay counters or None.", NULL},
    {"live_tail_stats", (getter)Connection_get_live_tail_stats, NULL,
     "Changed slots of paged tables in memory and on pages, or None.", NULL},
    {"indexed_stats", (getter)Connection_get_indexed_stats, NULL, "Indexed page I/O since open.", NULL},
    {"search_stats", (getter)Connection_get_search_stats, NULL, "Search work in the last execute.", NULL},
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
                            "buffer_pool", "paged_write", "write_memory", "temp_directory", "write_spill_limit",
                            "key", "key_iterations", "page_compression", "max_prepared_transactions", NULL};
    const char *snapshot, *load, *live, *temp_directory, *key_data;
    int reader, paged_write;
    Py_ssize_t memory_limit, sort_memory, buffer_pool, write_memory, write_spill_limit, key_size, max_prepared;
    unsigned long key_iterations;
    const char *page_compression;
    PyObject *timeout, *key;
    db_config_t config;
    db_status_t status;
    db_t *db;
    Connection *c;
    (void)self;
    snapshot = load = live = temp_directory = NULL;
    reader = paged_write = 0;
    memory_limit = sort_memory = buffer_pool = write_memory = write_spill_limit = max_prepared = -1;
    timeout = key = NULL;
    key_iterations = 0;
    page_compression = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|$zzzpnnOnpnznOkzn:connect", names, &snapshot, &load,
                                     &live, &reader, &memory_limit, &sort_memory, &timeout, &buffer_pool, &paged_write,
                                     &write_memory, &temp_directory, &write_spill_limit, &key, &key_iterations,
                                     &page_compression, &max_prepared))
        return NULL;
    if (page_compression && strcmp(page_compression, "lz4") && strcmp(page_compression, "off")) {
        PyErr_SetString(PyExc_ValueError, "page_compression is 'lz4' or 'off'");
        return NULL;
    }
    if (key_bytes(key, &key_data, &key_size) < 0) return NULL;
    if (key_data && !live) {
        PyErr_SetString(PyExc_ValueError, "key applies to live directories");
        return NULL;
    }
    if ((snapshot != NULL) + (load != NULL) + (live != NULL) > 1) {
        PyErr_SetString(PyExc_ValueError, "choose one of snapshot, load and live");
        return NULL;
    }
    if (write_spill_limit < -1 || (write_spill_limit >= 0 && !paged_write)) {
        PyErr_SetString(PyExc_ValueError, "write_spill_limit requires paged_write and a nonnegative byte count");
        return NULL;
    }
    if (write_memory < -1 || (write_memory >= 0 && !paged_write)) {
        PyErr_SetString(PyExc_ValueError, "write_memory requires paged_write and a nonnegative byte count");
        return NULL;
    }
    if (paged_write && (!live || reader)) {
        PyErr_SetString(PyExc_ValueError, "paged_write requires live and excludes reader");
        return NULL;
    }
    if (reader && !live) {
        PyErr_SetString(PyExc_ValueError, "reader applies to live directories");
        return NULL;
    }
    db_config_init(&config);
    if (memory_limit >= 0) config.memory_limit = (size_t)memory_limit;
    if (buffer_pool >= 0) config.buffer_pool_size = (size_t)buffer_pool;
    config.encryption_key = key_data;
    config.encryption_key_size = (size_t)key_size;
    config.encryption_iterations = key_iterations;
    config.page_compression = page_compression && !strcmp(page_compression, "lz4");
    db = NULL;
    if (snapshot) status = db_open_snapshot_reader(&config, snapshot, &db);
    else if (load) status = db_open_snapshot(&config, load, &db);
    else if (paged_write) status = db_open_paged_writer(&config, live, &db);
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
                message = status == DB_DENIED && live ?
                    PyUnicode_FromFormat("cannot open %s: %s (%s)", path, db_status_name(status),
                                         key_data ? "the key does not open this encrypted store"
                                                  : "the store is encrypted: give its key") :
                    status == DB_STATE && live && key_data ?
                    PyUnicode_FromFormat("cannot open %s: %s (a key was given for a plain store, or the store "
                                         "cannot be opened in this mode)", path, db_status_name(status)) :
                    PyUnicode_FromFormat("cannot open %s: %s", path, db_status_name(status));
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
    if (temp_directory) status = db_set_temp_directory(db, temp_directory);
    if (status == DB_OK && write_memory >= 0)
        status = db_set_paged_write_memory(db, (size_t)write_memory);
    if (status == DB_OK && write_spill_limit >= 0)
        status = db_set_paged_spill_limit(db, (size_t)write_spill_limit);
    if (status != DB_OK) {
        raise_status(db, status);
        db_close(db);
        return NULL;
    }
    if (sort_memory >= 0) db_set_sort_memory(db, (size_t)sort_memory);
    if (max_prepared >= 0) db_set_max_prepared_transactions(db, (long)max_prepared);
    c = PyObject_New(Connection, &ConnectionType);
    if (!c) { db_close(db); return NULL; }
    c->db = db;
    c->search_valid = 0;
    c->views = NULL;
    c->vector_indexes = NULL;
    c->changes = 0;
    c->timeout = 0;
    c->timed_out = 0;
    c->armed = 0;
    c->graph_busy = 0;
    c->pool = NULL;
    c->cache = PyDict_New();
    if (!c->cache) { Py_DECREF(c); return NULL; }
    if (set_timeout(c, timeout) < 0) { Py_DECREF(c); return NULL; }
    return (PyObject *)c;
}

static int maintenance_config(db_config_t *config, Py_ssize_t memory, PyObject *secondary)
{
    db_config_init(config);
    if (memory >= 0) config->memory_limit = (size_t)memory;
    if (secondary == Py_None) return 1;
    if (PyBool_Check(secondary)) {
        config->paged_secondary = secondary == Py_True;
        return 1;
    }
    /* The setting's names: on (lists), entries, off. */
    if (PyUnicode_Check(secondary)) {
        if (PyUnicode_CompareWithASCIIString(secondary, "on") == 0) config->paged_secondary = 1;
        else if (PyUnicode_CompareWithASCIIString(secondary, "entries") == 0) config->paged_secondary = 2;
        else if (PyUnicode_CompareWithASCIIString(secondary, "off") == 0) config->paged_secondary = 0;
        else secondary = NULL;
        if (secondary) return 1;
    }
    PyErr_SetString(PyExc_TypeError, "paged_secondary must be True, False, None, 'on', 'entries' or 'off'");
    return 0;
}

static PyObject *dsadb_compact_paged(PyObject *self, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"directory", "memory_limit", "archive", "paged_secondary", NULL};
    PyObject *secondary;
    db_config_t config;
    Py_ssize_t memory;
    const char *path, *archive;
    db_status_t status;
    db_paged_compact_stats_t stats;
    (void)self;
    memory = -1;
    archive = NULL;
    secondary = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "s|nz$O:compact_paged", names,
                                     &path, &memory, &archive, &secondary))
        return NULL;
    if (!maintenance_config(&config, memory, secondary)) return NULL;
    Py_BEGIN_ALLOW_THREADS
    status = db_compact_paged(&config, path, archive, &stats);
    Py_END_ALLOW_THREADS
    if (status != DB_OK) return raise_status(NULL, status);
    return Py_BuildValue("{s:O,s:k,s:k,s:k,s:k,s:k,s:k,s:K,s:K}",
        "indexed_before", stats.indexed_before ? Py_True : Py_False, "pages_before", stats.pages_before, "pages_after", stats.pages_after,
        "serial_before", stats.serial_before, "serial_after", stats.serial_after,
        "segments", stats.segments, "changed_slots", stats.changed_slots,
        "memory_peak", (unsigned long long)stats.memory.peak,
        "memory_limit", (unsigned long long)stats.memory.limit);
}

static PyObject *dsadb_rebuild_live_index(PyObject *self, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"directory", "memory_limit", "paged_secondary", NULL};
    PyObject *secondary;
    db_config_t config;
    Py_ssize_t memory;
    const char *path;
    db_status_t status;
    (void)self;
    memory = -1;
    secondary = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "s|n$O:rebuild_live_index", names,
                                     &path, &memory, &secondary))
        return NULL;
    if (!maintenance_config(&config, memory, secondary)) return NULL;
    Py_BEGIN_ALLOW_THREADS
    status = db_rebuild_live_index(&config, path);
    Py_END_ALLOW_THREADS
    if (status != DB_OK) return raise_status(NULL, status);
    Py_RETURN_NONE;
}

static PyMethodDef module_methods[] = {
    {"compact_paged", (PyCFunction)(void (*)(void))dsadb_compact_paged, METH_VARARGS | METH_KEYWORDS,
     "compact_paged(directory, memory_limit=-1, archive=None, *, paged_secondary=None)\n"
     "Stream a closed live store into a compacted base. Return page, history and memory statistics."},
    {"rebuild_live_index", (PyCFunction)(void (*)(void))dsadb_rebuild_live_index, METH_VARARGS | METH_KEYWORDS,
     "rebuild_live_index(directory, memory_limit=-1, *, paged_secondary=None)\n"
     "Rebuild a closed live directory's index from its existing compacted generation."},
    {"connect", (PyCFunction)(void (*)(void))dsadb_connect, METH_VARARGS | METH_KEYWORDS,
     "connect(*, snapshot=None, load=None, live=None, reader=False, memory_limit=None, sort_memory=None, "
     "timeout=None, buffer_pool=None, paged_write=False, write_memory=-1, temp_directory=None, write_spill_limit=-1, "
     "key=None, key_iterations=0, page_compression=None)"},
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
    KeyViewType.tp_dealloc = (destructor)KeyView_dealloc;
    KeyViewType.tp_flags = Py_TPFLAGS_DEFAULT;
    KeyViewType.tp_methods = KeyView_methods;
    if (PyType_Ready(&KeyViewType) < 0) return NULL;
    if (VectorIndex_ready() < 0) return NULL;
    if (PyType_Ready(&ConnectionType) < 0) return NULL;
    PoolType.tp_name = "dsadb.Pool";
    PoolType.tp_basicsize = sizeof(Pool);
    PoolType.tp_dealloc = (destructor)Pool_dealloc;
    PoolType.tp_flags = Py_TPFLAGS_DEFAULT;
    PoolType.tp_doc = "Copies of a live database that many threads' statements run on at once.";
    PoolType.tp_methods = Pool_methods;
    if (PyType_Ready(&PoolType) < 0) return NULL;
    PoolSessionType.tp_name = "dsadb.PoolSession";
    PoolSessionType.tp_basicsize = sizeof(PoolSession);
    PoolSessionType.tp_dealloc = (destructor)PoolSession_dealloc;
    PoolSessionType.tp_flags = Py_TPFLAGS_DEFAULT;
    PoolSessionType.tp_doc = "One thread's statements on a pool.";
    PoolSessionType.tp_methods = PoolSession_methods;
    if (PyType_Ready(&PoolSessionType) < 0) return NULL;
#ifdef DB_ARROW
    ArrowResultType.tp_dealloc = (destructor)ArrowResult_dealloc;
    ArrowResultType.tp_flags = Py_TPFLAGS_DEFAULT;
    ArrowResultType.tp_methods = ArrowResult_methods;
    if (PyType_Ready(&ArrowResultType) < 0) return NULL;
#endif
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
    decimal = PyImport_ImportModule("json");
    if (!decimal) { Py_DECREF(m); return NULL; }
    json_dumps = PyObject_GetAttrString(decimal, "dumps");
    Py_DECREF(decimal);
    if (!json_dumps) { Py_DECREF(m); return NULL; }
    backslash_text = PyUnicode_FromString("\\");
    double_backslash_text = PyUnicode_FromString("\\\\");
    quote_text = PyUnicode_FromString("\"");
    double_quote_text = PyUnicode_FromString("\"\"");
    comma_text = PyUnicode_FromString(",");
    if (!backslash_text || !double_backslash_text || !quote_text || !double_quote_text || !comma_text) {
        Py_DECREF(m);
        return NULL;
    }
    {
        PyObject *fields;
        size_t i;
        fields = PyDict_New();
        if (!fields) { Py_DECREF(m); return NULL; }
        for (i = 0; error_tags[i]; i++)
            if (PyDict_SetItemString(fields, error_names[i], Py_None) < 0) {
                Py_DECREF(fields);
                Py_DECREF(m);
                return NULL;
            }
        DsadbError = PyErr_NewException("dsadb.Error", NULL, fields);
        Py_DECREF(fields);
    }
    if (!DsadbError) { Py_DECREF(m); return NULL; }
    Py_INCREF(DsadbError);
    if (PyModule_AddObject(m, "Error", DsadbError) < 0) { Py_DECREF(m); return NULL; }
    Py_INCREF(&ConnectionType);
    if (PyModule_AddObject(m, "Connection", (PyObject *)&ConnectionType) < 0) { Py_DECREF(m); return NULL; }
    Py_INCREF(&KeyViewType);
    if (PyModule_AddObject(m, "IntegerMap", (PyObject *)&KeyViewType) < 0) { Py_DECREF(m); return NULL; }
    Py_INCREF(&VectorIndexType);
    if (PyModule_AddObject(m, "VectorIndex", (PyObject *)&VectorIndexType) < 0) {
        Py_DECREF(&VectorIndexType);
        Py_DECREF(m);
        return NULL;
    }
    if (!Missing) Missing = PyObject_CallObject((PyObject *)&PyBaseObject_Type, NULL);
    if (!Missing) { Py_DECREF(m); return NULL; }
    Py_INCREF(Missing);
    if (PyModule_AddObject(m, "MISSING", Missing) < 0) { Py_DECREF(m); return NULL; }
    if (PyModule_AddStringConstant(m, "version", db_version()) < 0) { Py_DECREF(m); return NULL; }
    return m;
}
