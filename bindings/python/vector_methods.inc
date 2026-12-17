/* Native vector projections: kept separate from SQL's exact ORDER BY and
 * the graph/integer-map bindings. This file is included by dsadb_module.c. */
#include <float.h>

#define PY_VECTOR_MAX_PARAMS 1024
#define PY_VECTOR_MAX_BYTES (1024UL * 1024UL)
#define PY_VECTOR_MAX_K 10000
#define PY_VECTOR_MAX_BATCH 64
#define PY_VECTOR_MAX_BATCH_COORDS 262144UL
#define PY_VECTOR_MAX_BATCH_HITS 65536UL

struct VectorIndex {
    PyObject_HEAD
    db_vector_knn_t *index;
    Connection *connection;
    VectorIndex *prev, *next;
    size_t dimensions, max_rows;
};

static PyTypeObject VectorIndexType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "dsadb.VectorIndex",
    sizeof(VectorIndex),
};

static void unlink_vector_index(VectorIndex *v)
{
    if (!v->index) return;
    if (v->prev) v->prev->next = v->next;
    else v->connection->vector_indexes = v->next;
    if (v->next) v->next->prev = v->prev;
    db_vector_knn_free(v->index);
    v->index = NULL;
    v->prev = v->next = NULL;
    Py_CLEAR(v->connection);
}

static void VectorIndex_dealloc(VectorIndex *v)
{
    unlink_vector_index(v);
    Py_TYPE(v)->tp_free((PyObject *)v);
}

static int vector_index_ready(VectorIndex *v)
{
    if (!v->index) {
        raise_module("55000", "the vector index is closed");
        return 0;
    }
    return check_open(v->connection) == 0;
}

static PyObject *VectorIndex_close(VectorIndex *v, PyObject *unused)
{
    (void)unused;
    unlink_vector_index(v);
    Py_RETURN_NONE;
}

static PyObject *VectorIndex_enter(VectorIndex *v, PyObject *unused)
{
    (void)unused;
    if (!vector_index_ready(v)) return NULL;
    Py_INCREF(v);
    return (PyObject *)v;
}

static PyObject *VectorIndex_exit(VectorIndex *v, PyObject *args)
{
    (void)args;
    unlink_vector_index(v);
    Py_RETURN_FALSE;
}

static PyObject *VectorIndex_get_closed(VectorIndex *v, void *closure)
{
    (void)closure;
    return PyBool_FromLong(v->index == NULL);
}

static PyObject *VectorIndex_get_dimensions(VectorIndex *v, void *closure)
{
    (void)closure;
    return PyLong_FromSize_t(v->dimensions);
}

static int vector_unsigned(PyObject *arg, const char *name, size_t lo, size_t hi, size_t *out)
{
    size_t n;
    if (!PyLong_CheckExact(arg)) {
        PyErr_Format(PyExc_TypeError, "%s must be an integer", name);
        return 0;
    }
    n = PyLong_AsSize_t(arg);
    if (PyErr_Occurred() || n < lo || n > hi) {
        PyErr_Clear();
        PyErr_Format(PyExc_ValueError, "%s must be in %zu..%zu", name, lo, hi);
        return 0;
    }
    *out = n;
    return 1;
}

/* Exact built-ins only. A user iterator or __float__/__class__ callback
 * could close a connection while a native statement is being bound.
 * Holding the GIL protects list storage here: nothing calls user code. */
static Py_ssize_t vector_sequence_size(PyObject *arg, const char *name)
{
    if (PyTuple_CheckExact(arg)) return PyTuple_GET_SIZE(arg);
    if (PyList_CheckExact(arg)) return PyList_GET_SIZE(arg);
    PyErr_Format(PyExc_TypeError, "%s must be a list or tuple", name);
    return -1;
}

static PyObject *vector_item(PyObject *seq, Py_ssize_t i)
{
    return PyTuple_CheckExact(seq) ? PyTuple_GET_ITEM(seq, i) : PyList_GET_ITEM(seq, i);
}

static int vector_validate_params(PyObject *params, Py_ssize_t *count)
{
    PyObject *value;
    Py_ssize_t i, n, size;
    size_t budget;
    int overflow;
    *count = 0;
    if (params == Py_None) return 1;
    n = vector_sequence_size(params, "params");
    if (n < 0) return 0;
    if (n > PY_VECTOR_MAX_PARAMS) {
        PyErr_SetString(PyExc_ValueError, "params may contain at most 1024 scalars");
        return 0;
    }
    budget = PY_VECTOR_MAX_BYTES;
    for (i = 0; i < n; i++) {
        value = vector_item(params, i);
        size = 0;
        if (value == Py_None || PyBool_Check(value) || PyFloat_CheckExact(value)) continue;
        if (PyLong_CheckExact(value)) {
            (void)PyLong_AsLongLongAndOverflow(value, &overflow);
            if (!overflow && !PyErr_Occurred()) continue;
            PyErr_Clear();
            PyErr_SetString(PyExc_ValueError, "integer SQL parameter is outside signed 64-bit range");
            return 0;
        }
        if (PyUnicode_CheckExact(value)) {
            /* Reject large strings before asking CPython to cache UTF-8. */
            if ((size_t)PyUnicode_GET_LENGTH(value) > budget) goto limit;
            if (!PyUnicode_AsUTF8AndSize(value, &size)) return 0;
        } else if (PyBytes_CheckExact(value)) size = PyBytes_GET_SIZE(value);
        else {
            PyErr_SetString(PyExc_TypeError, "vector projection params must be built-in int, float, bool, str, bytes or None");
            return 0;
        }
        if ((size_t)size > budget) goto limit;
        budget -= (size_t)size;
    }
    *count = n;
    return 1;
limit:
    PyErr_SetString(PyExc_ValueError, "vector projection text and binary parameters exceed 1 MiB");
    return 0;
}

static PyObject *Connection_vector_index(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"sql", "dimensions", "max_rows", "params", "signature_bits", NULL};
    PyObject *sql, *dims_arg, *rows_arg, *params, *bits_arg;
    Py_ssize_t len, n, i;
    const char *text;
    size_t dimensions, max_rows, bits;
    db_stmt_t *s;
    db_vector_knn_t *index;
    db_status_t status;
    VectorIndex *v;
    params = Py_None;
    bits_arg = NULL;
    bits = 10;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "UOO|$OO:vector_index", names,
                                     &sql, &dims_arg, &rows_arg, &params, &bits_arg)) return NULL;
    if (check_open(c) < 0) return NULL;
    if (!PyUnicode_CheckExact(sql)) {
        PyErr_SetString(PyExc_TypeError, "vector projection SQL must be a built-in str");
        return NULL;
    }
    if (!vector_unsigned(dims_arg, "dimensions", 1, 16000, &dimensions) ||
        !vector_unsigned(rows_arg, "max_rows", 1, 2147483647UL, &max_rows) ||
        (bits_arg && !vector_unsigned(bits_arg, "signature_bits", 1, 16, &bits))) return NULL;
    if ((size_t)PyUnicode_GET_LENGTH(sql) > PY_VECTOR_MAX_BYTES) {
        PyErr_SetString(PyExc_ValueError, "vector projection SQL exceeds 1 MiB");
        return NULL;
    }
    text = PyUnicode_AsUTF8AndSize(sql, &len);
    if (!text) return NULL;
    if ((size_t)len > PY_VECTOR_MAX_BYTES || memchr(text, '\0', (size_t)len)) {
        PyErr_SetString(PyExc_ValueError, "vector projection SQL must be at most 1 MiB with no NUL");
        return NULL;
    }
    if (!vector_validate_params(params, &n)) return NULL;
    c->search_valid = 0;
    arm_timeout(c);
    s = NULL;
    status = db_prepare(c->db, text, &s);
    if (status != DB_OK) return raise_failure(c, status);
    if ((size_t)n != db_parameter_count(s)) {
        raise_module("07001", "wrong number of vector projection parameters");
        db_finalize(s);
        return NULL;
    }
    for (i = 0; i < n; i++) {
        if (bind_one(s, (size_t)i+1, vector_item(params, i), c->db) < 0) {
            db_finalize(s);
            return NULL;
        }
    }
    index = NULL;
    status = db_vector_knn_build(s, dimensions, (unsigned int)bits, max_rows, &index);
    if (status != DB_OK) raise_failure(c, status);
    db_finalize(s);
    if (status != DB_OK) return NULL;
    c->changes = 0;
    v = PyObject_New(VectorIndex, &VectorIndexType);
    if (!v) { db_vector_knn_free(index); return NULL; }
    Py_INCREF(c);
    v->connection = c;
    v->index = index;
    v->dimensions = dimensions;
    v->max_rows = max_rows;
    v->prev = NULL;
    v->next = c->vector_indexes;
    if (v->next) v->next->prev = v;
    c->vector_indexes = v;
    return (PyObject *)v;
}

static int vector_search_options(VectorIndex *v, PyObject *k_arg, PyObject *radius_arg, PyObject *cap_arg,
                                 size_t *k, db_vector_ann_options_t *options, int *approximate)
{
    size_t radius, cap;
    *k = 10;
    radius = cap = 0;
    if (!vector_index_ready(v)) return 0;
    if (k_arg && !vector_unsigned(k_arg, "k", 1, PY_VECTOR_MAX_K, k)) return 0;
    *approximate = radius_arg != Py_None || cap_arg != Py_None;
    if (*approximate && (radius_arg == Py_None || cap_arg == Py_None)) {
        PyErr_SetString(PyExc_ValueError, "approximate search requires both radius and max_candidates");
        return 0;
    }
    if (*approximate && (!vector_unsigned(radius_arg, "radius", 0, 2, &radius) ||
                         !vector_unsigned(cap_arg, "max_candidates", 1, 2147483647UL, &cap))) return 0;
    if (*k > v->max_rows) *k = v->max_rows;
    options->hamming_radius = (unsigned int)radius;
    options->max_candidates = cap;
    return 1;
}

static int vector_coordinates(PyObject *query, size_t dimensions, double *coords, Py_ssize_t batch_index)
{
    PyObject *value;
    size_t i;
    Py_ssize_t n;
    const char *name;
    char label[48];
    name = "query";
    if (batch_index >= 0) {
        PyOS_snprintf(label, sizeof(label), "query %zd", batch_index);
        name = label;
    }
    n = vector_sequence_size(query, name);
    if (n < 0) return 0;
    if ((size_t)n != dimensions) {
        PyErr_Format(PyExc_ValueError, "%s must have exactly %zu coordinates", name, dimensions);
        return 0;
    }
    for (i = 0; i < dimensions; i++) {
        value = vector_item(query, (Py_ssize_t)i);
        if (!PyFloat_CheckExact(value) && !PyLong_CheckExact(value)) {
            PyErr_Format(PyExc_TypeError, "%s coordinates must be built-in int or float", name);
            return 0;
        }
        coords[i] = PyFloat_AsDouble(value);
        if (PyErr_Occurred()) return 0;
        if (!(coords[i] >= -DBL_MAX && coords[i] <= DBL_MAX)) {
            PyErr_Format(PyExc_ValueError, "%s coordinates must be finite", name);
            return 0;
        }
    }
    return 1;
}

static PyObject *vector_result(const db_vector_neighbor_t *hits, size_t count,
                               const db_vector_knn_stats_t *stats, int approximate)
{
    PyObject *rows, *value, *stats_obj;
    size_t i;
    rows = PyList_New((Py_ssize_t)count);
    if (!rows) return NULL;
    for (i = 0; i < count; i++) {
        value = Py_BuildValue("(ld)", hits[i].id, hits[i].distance);
        if (!value) { Py_DECREF(rows); return NULL; }
        PyList_SET_ITEM(rows, (Py_ssize_t)i, value);
    }
    stats_obj = Py_BuildValue("{s:s,s:K,s:K,s:K}", "mode", approximate ? "approximate" : "exact",
        "indexed", (unsigned long long)stats->indexed, "examined", (unsigned long long)stats->examined,
        "buckets_probed", (unsigned long long)stats->buckets_probed);
    if (!stats_obj) { Py_DECREF(rows); return NULL; }
    return Py_BuildValue("(NN)", rows, stats_obj);
}

static PyObject *VectorIndex_search(VectorIndex *v, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"query", "k", "radius", "max_candidates", NULL};
    PyObject *query, *k_arg, *radius_arg, *cap_arg, *result;
    size_t k, count;
    double *coords;
    db_vector_neighbor_t *hits;
    db_vector_ann_options_t options;
    db_vector_knn_stats_t stats;
    db_status_t status;
    Connection *c;
    int approximate;
    k_arg = NULL;
    radius_arg = cap_arg = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|$OOO:search", names,
                                     &query, &k_arg, &radius_arg, &cap_arg)) return NULL;
    if (!vector_search_options(v, k_arg, radius_arg, cap_arg, &k, &options, &approximate)) return NULL;
    coords = PyMem_Malloc(v->dimensions * sizeof(*coords));
    if (!coords) return PyErr_NoMemory();
    if (!vector_coordinates(query, v->dimensions, coords, -1)) { PyMem_Free(coords); return NULL; }
    hits = PyMem_Malloc(k * sizeof(*hits));
    if (!hits) { PyMem_Free(coords); return PyErr_NoMemory(); }
    c = v->connection;
    arm_timeout(c);
    status = db_vector_knn_search(v->index, coords, v->dimensions, k, approximate ? &options : NULL,
                                  hits, &count, &stats);
    PyMem_Free(coords);
    result = status == DB_OK ? vector_result(hits, count, &stats, approximate) : raise_failure(c, status);
    PyMem_Free(hits);
    return result;
}

static PyObject *VectorIndex_search_many(VectorIndex *v, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"queries", "k", "radius", "max_candidates", NULL};
    PyObject *queries, *k_arg, *radius_arg, *cap_arg, *results, *result;
    Py_ssize_t n, i;
    size_t k, count;
    double *coords;
    db_vector_neighbor_t *hits;
    db_vector_ann_options_t options;
    db_vector_knn_stats_t stats;
    db_status_t status;
    Connection *c;
    int approximate;
    k_arg = NULL;
    radius_arg = cap_arg = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|$OOO:search_many", names,
                                     &queries, &k_arg, &radius_arg, &cap_arg)) return NULL;
    if (!vector_search_options(v, k_arg, radius_arg, cap_arg, &k, &options, &approximate)) return NULL;
    n = vector_sequence_size(queries, "queries");
    if (n < 0) return NULL;
    if (!n || n > PY_VECTOR_MAX_BATCH) {
        PyErr_SetString(PyExc_ValueError, "search_many requires 1..64 queries");
        return NULL;
    }
    if (v->dimensions > PY_VECTOR_MAX_BATCH_COORDS / (size_t)n ||
        k > PY_VECTOR_MAX_BATCH_HITS / (size_t)n) {
        PyErr_SetString(PyExc_ValueError, "search_many exceeds 262144 coordinates or 65536 result slots");
        return NULL;
    }
    /* Validate before executing any query; these bounded arrays are Python
     * scratch, separate from the database's native memory accounting. */
    coords = PyMem_Malloc((size_t)n * v->dimensions * sizeof(*coords));
    if (!coords) return PyErr_NoMemory();
    for (i = 0; i < n; i++) {
        if (!vector_coordinates(vector_item(queries, i), v->dimensions,
                                coords + (size_t)i * v->dimensions, i)) {
            PyMem_Free(coords);
            return NULL;
        }
    }
    hits = PyMem_Malloc(k * sizeof(*hits));
    if (!hits) { PyMem_Free(coords); return PyErr_NoMemory(); }
    results = PyList_New(n);
    if (!results) goto done;
    c = v->connection;
    /* One Connection.timeout deadline for the call, not one per query. */
    arm_timeout(c);
    for (i = 0; i < n; i++) {
        status = db_vector_knn_search(v->index, coords + (size_t)i * v->dimensions,
                                      v->dimensions, k, approximate ? &options : NULL,
                                      hits, &count, &stats);
        if (status != DB_OK) {
            raise_status_at(c->db, status, i);
            Py_CLEAR(results);
            break;
        }
        result = vector_result(hits, count, &stats, approximate);
        if (!result) { Py_CLEAR(results); break; }
        PyList_SET_ITEM(results, i, result);
    }
done:
    PyMem_Free(coords);
    PyMem_Free(hits);
    return results;
}

static PyMethodDef VectorIndex_methods[] = {
    {"search", (PyCFunction)(void (*)(void))VectorIndex_search, METH_VARARGS | METH_KEYWORDS,
     "search(query, *, k=10, radius=None, max_candidates=None) -> (hits, stats)."},
    {"search_many", (PyCFunction)(void (*)(void))VectorIndex_search_many, METH_VARARGS | METH_KEYWORDS,
     "search_many(queries, *, k=10, radius=None, max_candidates=None) -> ordered list of (hits, stats)."},
    {"close", (PyCFunction)VectorIndex_close, METH_NOARGS, "Release the native projection."},
    {"__enter__", (PyCFunction)VectorIndex_enter, METH_NOARGS, NULL},
    {"__exit__", (PyCFunction)VectorIndex_exit, METH_VARARGS, NULL},
    {NULL, NULL, 0, NULL}
};

static PyGetSetDef VectorIndex_getset[] = {
    {"closed", (getter)VectorIndex_get_closed, NULL, "Whether this projection was released.", NULL},
    {"dimensions", (getter)VectorIndex_get_dimensions, NULL, "Number of query coordinates.", NULL},
    {NULL, NULL, NULL, NULL, NULL}
};

static int VectorIndex_ready(void)
{
    VectorIndexType.tp_dealloc = (destructor)VectorIndex_dealloc;
    VectorIndexType.tp_flags = Py_TPFLAGS_DEFAULT;
    VectorIndexType.tp_doc = "In-memory, same-connection cosine candidate projection.";
    VectorIndexType.tp_methods = VectorIndex_methods;
    VectorIndexType.tp_getset = VectorIndex_getset;
    return PyType_Ready(&VectorIndexType);
}
