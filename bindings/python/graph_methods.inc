/* Graph analytics for dsadb_module.c, which includes this file once. */

enum api_kind { API_LABELS, API_SIZES, API_COUNT, API_CONNECTED, API_PATHS, API_COSTS, API_FROM,
                API_NEAREST, API_NEAREST_PATHS, API_TWO, API_TWO_PATHS, API_COMPARE, API_COMPARE_PATHS,
                API_COMPARE_TWO, API_COMPARE_TWO_PATHS, API_RISK, API_TOPOLOGY };

typedef struct api_query {
    PyObject *sql, *params, *closed;
    db_graph_pair_t *pairs;
    size_t count, max_rows;
    enum api_kind kind;
    db_graph_connectivity_t mode;
    db_graph_route_options_t options;
    long start;
    long *sources, *targets;
    size_t source_count, target_count, max_candidates, max_work;
} api_query_t;

static int api_limit(PyObject *value, size_t *out)
{
    *out = (size_t)-1;
    if (value == Py_None) return 0;
    if (PyLong_CheckExact(value)) {
        *out = PyLong_AsSize_t(value);
        if (!PyErr_Occurred() && *out && *out < 2147483647UL) return 0;
    }
    PyErr_SetString(PyExc_ValueError, "max_rows must be in 1..2147483646");
    return -1;
}

static int api_pairs(api_query_t *q, PyObject *input)
{
    PyObject *seq, *pair;
    Py_ssize_t n, i;
    seq = PySequence_Tuple(input);
    if (!seq) return -1;
    n = PyTuple_GET_SIZE(seq);
    q->count = (size_t)n;
    if (n) {
        q->pairs = PyMem_Calloc((size_t)n, sizeof(*q->pairs));
        if (!q->pairs) { Py_DECREF(seq); PyErr_NoMemory(); return -1; }
    }
    for (i = 0; i < n; ++i) {
        pair = PySequence_Tuple(PyTuple_GET_ITEM(seq, i));
        if (!pair) { Py_DECREF(seq); return -1; }
        if (PyTuple_GET_SIZE(pair) != 2 || !PyLong_CheckExact(PyTuple_GET_ITEM(pair, 0)) ||
            !PyLong_CheckExact(PyTuple_GET_ITEM(pair, 1))) {
            Py_DECREF(pair);
            Py_DECREF(seq);
            PyErr_SetString(PyExc_ValueError, "expected integer (start, target) pairs");
            return -1;
        }
        q->pairs[i].start = PyLong_AsLong(PyTuple_GET_ITEM(pair, 0));
        if (!PyErr_Occurred()) q->pairs[i].target = PyLong_AsLong(PyTuple_GET_ITEM(pair, 1));
        Py_DECREF(pair);
        if (PyErr_Occurred() || q->pairs[i].start < DB_INTEGER_MIN || q->pairs[i].start > DB_INTEGER_MAX ||
            q->pairs[i].target < DB_INTEGER_MIN || q->pairs[i].target > DB_INTEGER_MAX) {
            Py_DECREF(seq);
            PyErr_SetString(PyExc_ValueError, "graph IDs must be signed 32-bit integers");
            return -1;
        }
    }
    Py_DECREF(seq);
    return 0;
}

static PyObject *api_partition(Connection *c, api_query_t *q, db_graph_partition_t *p)
{
    size_t i, n, j, a, b, *counts = NULL;
    db_status_t status;
    PyObject *answer, *item;
    if (q->kind == API_COUNT) return PyLong_FromSize_t(p->groups);
    if (q->kind == API_SIZES) {
        status = db_graph_partition_sizes(c->db, p, &counts);
        if (status != DB_OK) return raise_failure(c, status);
    }
    n = q->kind == API_SIZES ? p->groups : q->kind == API_CONNECTED ? q->count : p->count;
    answer = PyList_New((Py_ssize_t)n);
    j = 0;
    if (answer) for (i = 0; i < (q->kind == API_CONNECTED ? n : p->count); ++i) {
        if (q->kind == API_CONNECTED) {
            a = db_graph_partition_find(p, q->pairs[i].start);
            b = db_graph_partition_find(p, q->pairs[i].target);
            if (a == p->count || b == p->count) { item = Py_None; Py_INCREF(item); }
            else item = PyBool_FromLong(p->rows[a].label == p->rows[b].label);
        } else if (counts) {
            if (!counts[i]) continue;
            item = Py_BuildValue("(ln)", p->rows[i].vertex, (Py_ssize_t)counts[i]);
        } else item = Py_BuildValue("(ll)", p->rows[i].vertex, p->rows[i].label);
        if (!item) { Py_CLEAR(answer); break; }
        PyList_SET_ITEM(answer, (Py_ssize_t)j++, item);
    }
    db_free_bytes(c->db, counts);
    return answer;
}

static unsigned long long api_cost(db_graph_cost_t cost)
{
    return ((unsigned long long)cost.high << 32) | cost.low;
}

static PyObject *api_cost_rows(db_graph_cost_row_t *rows, size_t count)
{
    PyObject *answer, *item;
    size_t i;
    answer = PyList_New((Py_ssize_t)count);
    if (!answer) return NULL;
    for (i = 0; i < count; ++i) {
        item = Py_BuildValue("(lK)", rows[i].vertex, api_cost(rows[i].cost));
        if (!item) { Py_DECREF(answer); return NULL; }
        PyList_SET_ITEM(answer, (Py_ssize_t)i, item);
    }
    return answer;
}

static PyObject *api_routes(const api_query_t *q, const db_graph_route_t *routes)
{
    size_t i;
    PyObject *answer, *item, *ids;
    unsigned long long cost;
    answer = PyList_New((Py_ssize_t)q->count);
    if (!answer) return NULL;
    for (i = 0; i < q->count; ++i) {
        if (!routes[i].found) { item = Py_None; Py_INCREF(item); }
        else {
            cost = api_cost(routes[i].cost);
            if (q->kind == API_COSTS) item = PyLong_FromUnsignedLongLong(cost);
            else {
                ids = graph_tuple(&routes[i].path);
                item = ids ? Py_BuildValue("(KN)", cost, ids) : NULL;
            }
        }
        if (!item) { Py_DECREF(answer); return NULL; }
        PyList_SET_ITEM(answer, (Py_ssize_t)i, item);
    }
    return answer;
}

static PyObject *api_nearest_value(const db_graph_nearest_t *result, size_t i)
{
    const db_graph_nearest_row_t *row = result->rows + i;
    PyObject *ids;
    if (row->hops == DB_GRAPH_UNREACHABLE) Py_RETURN_NONE;
    if (result->paths) {
        ids = graph_tuple(result->paths+i);
        return ids ? Py_BuildValue("(KN)", api_cost(row->cost), ids) : NULL;
    }
    return Py_BuildValue("(llKn)", row->vertex, row->source, api_cost(row->cost),
                         (Py_ssize_t)row->hops);
}

static int api_comparison(enum api_kind kind)
{
    return kind == API_COMPARE || kind == API_COMPARE_PATHS ||
           kind == API_COMPARE_TWO || kind == API_COMPARE_TWO_PATHS;
}

static PyObject *api_nearest_entry(const db_graph_nearest_t *result, size_t i, int two)
{
    PyObject *item, *primary, *backup;
    primary = api_nearest_value(result, i);
    if (!two || !primary || primary == Py_None) return primary;
    backup = api_nearest_value(result, i+1);
    item = backup ? PyTuple_Pack(2, primary, backup) : NULL;
    Py_DECREF(primary);
    Py_XDECREF(backup);
    return item;
}

static PyObject *api_nearest_rows(const db_graph_nearest_t *result, const db_graph_nearest_t *before, int two)
{
    size_t i, width = two ? 2 : 1;
    PyObject *answer, *item, *a, *b;
    answer = PyList_New((Py_ssize_t)(result->count / width));
    if (!answer) return NULL;
    for (i = 0; i < result->count; i += width) {
        if (before) {
            a = api_nearest_entry(before, i, two);
            b = a ? api_nearest_entry(result, i, two) : NULL;
            item = b ? PyTuple_Pack(2, a, b) : NULL;
            Py_XDECREF(a);
            Py_XDECREF(b);
        } else item = api_nearest_entry(result, i, two);
        if (!item) { Py_DECREF(answer); return NULL; }
        PyList_SET_ITEM(answer, (Py_ssize_t)(i/width), item);
    }
    return answer;
}

/* Summing many path deltas may cross 2^64. Preserve the full integer
 * even on platforms on which unsigned long is 32 bits. */
static PyObject *api_risk_cost(const db_graph_risk_row_t *row)
{
    PyObject *low, *high, *bits, *shifted, *sum;
    low = PyLong_FromUnsignedLongLong(api_cost(row->extra_cost));
    if (!low || !row->extra_high) return low;
    high = PyLong_FromSize_t(row->extra_high);
    bits = high ? PyLong_FromLong(64) : NULL;
    shifted = bits ? PyNumber_Lshift(high, bits) : NULL;
    sum = shifted ? PyNumber_Or(shifted, low) : NULL;
    Py_XDECREF(shifted);
    Py_XDECREF(bits);
    Py_XDECREF(high);
    Py_DECREF(low);
    return sum;
}

static PyObject *api_risk_rows(const db_graph_risk_t *risk)
{
    PyObject *rows, *item, *extra;
    size_t i;
    rows = PyList_New((Py_ssize_t)risk->count);
    if (!rows) return NULL;
    for (i = 0; i < risk->count; ++i) {
        const db_graph_risk_row_t *r = risk->rows + i;
        extra = api_risk_cost(r);
        item = extra ? Py_BuildValue("(slnnnnnN)", r->is_vertex ? "vertex" : "edge", r->id,
                                     (Py_ssize_t)r->lost, (Py_ssize_t)r->newly_exposed,
                                     (Py_ssize_t)r->lost_both, (Py_ssize_t)r->changed_source,
                                     (Py_ssize_t)r->higher_cost, extra) : NULL;
        if (!item) { Py_DECREF(rows); return NULL; }
        PyList_SET_ITEM(rows, (Py_ssize_t)i, item);
    }
    return Py_BuildValue("(nnKN)", (Py_ssize_t)risk->assigned_before,
                         (Py_ssize_t)risk->protected_before, (unsigned long long)risk->work, rows);
}

static PyObject *api_topology_rows(const db_graph_topology_t *top)
{
    size_t i;
    PyObject *layers, *blocked, *cycle = NULL, *list, *v;
    layers = PyList_New((Py_ssize_t)top->layers);
    blocked = layers ? PyList_New(0) : NULL;
    if (!blocked) goto failure;
    for (i = 0; i < top->layers; ++i) {
        list = PyList_New(0);
        if (!list) goto failure;
        PyList_SET_ITEM(layers, (Py_ssize_t)i, list);
    }
    for (i = 0; i < top->count; ++i) {
        const db_graph_layer_t *row = top->rows+i;
        int rc;
        list = row->layer == DB_GRAPH_UNREACHABLE ? blocked :
               PyList_GET_ITEM(layers, (Py_ssize_t)row->layer);
        v = PyLong_FromLong(row->vertex);
        if (!v) goto failure;
        rc = PyList_Append(list, v);
        Py_DECREF(v);
        if (rc < 0) goto failure;
    }
    if (top->cycle_count) {
        cycle = PyTuple_New((Py_ssize_t)top->cycle_count);
        if (!cycle) goto failure;
        for (i = 0; i < top->cycle_count; ++i) {
            v = PyLong_FromLong(top->cycle[i]);
            if (!v) goto failure;
            PyTuple_SET_ITEM(cycle, (Py_ssize_t)i, v);
        }
    } else {
        cycle = Py_None;
        Py_INCREF(cycle);
    }
    return Py_BuildValue("(NNN)", layers, blocked, cycle);
failure:
    Py_XDECREF(cycle);
    Py_XDECREF(blocked);
    Py_XDECREF(layers);
    return NULL;
}

/* Finish all user iteration before borrowing the cached plan. One stale
 * schema/role retry. A failed native query never falls back to another read. */
static PyObject *api_run(Connection *c, api_query_t *q, PyObject *input)
{
    PyObject *params, *answer = NULL;
    db_stmt_t *s;
    db_status_t status;
    db_graph_partition_t part = {0};
    db_graph_risk_t risk = {0};
    db_graph_topology_t topology = {0};
    db_graph_nearest_t nearest = {0}, before = {0};
    db_graph_route_t *routes = NULL;
    db_graph_cost_row_t *rows = NULL;
    size_t row_count = 0;
    size_t i, n;
    int compare = api_comparison(q->kind);
    int attempt, two = q->kind == API_TWO || q->kind == API_TWO_PATHS ||
                       q->kind == API_COMPARE_TWO || q->kind == API_COMPARE_TWO_PATHS;
    if (check_open(c) < 0) return NULL;
    if (!PyUnicode_CheckExact(q->sql) ||
        PyUnicode_FindChar(q->sql, 0, 0, PyUnicode_GET_LENGTH(q->sql), 1) != -1) {
        PyErr_SetString(PyExc_ValueError, "expected SQL text without NUL");
        return NULL;
    }
    if (input) {
        if (api_pairs(q, input) < 0) goto done;
        if (check_open(c) < 0) goto done;
        if (!q->count) { answer = PyList_New(0); goto done; }
    }
    params = q->params == Py_None ? PyTuple_New(0) : PySequence_Tuple(q->params);
    if (!params) goto done;
    if (check_open(c) < 0) { Py_DECREF(params); goto done; }
    c->graph_busy = 1;
    c->search_valid = 0;
    arm_timeout(c);
    n = (size_t)PyTuple_GET_SIZE(params);
    for (attempt = 0; attempt < 2; ++attempt) {
        s = statement(c, q->sql);
        if (!s) break;
        if (n != db_parameter_count(s)) {
            raise_module("07001", "wrong number of graph parameters");
            break;
        }
        for (i = 0; i < n; ++i)
            if (bind_one(s, i+1, PyTuple_GET_ITEM(params, (Py_ssize_t)i), c->db) < 0) break;
        if (i != n) break;
        if (q->kind == API_TOPOLOGY)
            status = db_graph_topology_run(s, q->max_rows, q->options.closures, &topology);
        else if (q->kind == API_RISK)
            status = db_graph_closure_impacts(s, q->sources, q->source_count, q->targets, q->target_count,
                                              &q->options, q->max_candidates, q->max_work, &risk);
        else if (compare && two)
            status = db_graph_compare_two(s, q->sources, q->source_count, q->targets,
                                          q->target_count, &q->options, &before, &nearest);
        else if (compare)
            status = db_graph_compare_closures(s, q->sources, q->source_count, q->targets,
                                               q->target_count, &q->options, &before, &nearest);
        else if (two)
            status = db_graph_nearest_two(s, q->sources, q->source_count, q->targets,
                                          q->target_count, &q->options, &nearest);
        else if (q->kind == API_NEAREST || q->kind == API_NEAREST_PATHS)
            status = db_graph_nearest_sources(s, q->sources, q->source_count, q->targets,
                                              q->target_count, &q->options, &nearest);
        else if (q->kind == API_FROM)
            status = db_graph_costs_from(s, q->start, &q->options, &rows, &row_count);
        else if (q->kind == API_PATHS || q->kind == API_COSTS)
            status = db_graph_routes(s, q->pairs, q->count, &q->options, &routes);
        else status = db_graph_partition_filtered(s, q->mode, q->max_rows, q->options.closures, &part);
        if (status == DB_OK) {
            c->changes = 0;
            if (q->kind == API_TOPOLOGY) {
                answer = api_topology_rows(&topology);
                db_graph_topology_free(c->db, &topology);
            } else if (q->kind == API_RISK) {
                answer = api_risk_rows(&risk);
                db_graph_risk_free(c->db, &risk);
            } else if (compare || two || q->kind == API_NEAREST || q->kind == API_NEAREST_PATHS) {
                answer = api_nearest_rows(&nearest, compare ? &before : NULL, two);
                if (compare) db_graph_nearest_free(c->db, &before);
                db_graph_nearest_free(c->db, &nearest);
            } else if (q->kind == API_FROM) {
                answer = api_cost_rows(rows, row_count);
                db_free_bytes(c->db, rows);
            } else if (routes) {
                answer = api_routes(q, routes);
                db_graph_routes_free(c->db, routes, q->count);
            } else {
                answer = api_partition(c, q, &part);
                db_graph_partition_free(c->db, &part);
            }
            break;
        }
        if (attempt || !stale(c->db, status)) {
            const char *why = db_last_error(c->db)->message;
            if ((status == DB_LIMIT && (!strcmp(why, "graph exceeds max_rows") ||
                                        !strcmp(why, "graph exceeds max_targets") ||
                                        !strcmp(why, "too many visible roads for max_candidates") ||
                                        !strcmp(why, "closure ranking exceeds max_work") ||
                                        !strcmp(why, "graph exceeds max_output_ids"))) ||
                (status == DB_RANGE && !strcmp(why, "negative graph weight")))
                PyErr_SetString(PyExc_ValueError, why);
            else raise_failure(c, status);
            break;
        }
        if (PyDict_DelItem(c->cache, q->sql) < 0) break;
    }
    c->graph_busy = 0;
    Py_DECREF(params);
done:
    PyMem_Free(q->pairs);
    return answer;
}

static PyObject *api_dispatch(Connection *c, api_query_t *q, PyObject *input, PyObject *sources,
                              PyObject *targets, PyObject *source_limit, PyObject *target_limit);

static PyObject *api_graph_topology(Connection *c, PyObject *args, PyObject *kwargs)
{
    static char *names[] = {"sql", "params", "max_rows", "closures", NULL};
    PyObject *limit = Py_None;
    api_query_t q = {0};
    q.kind = API_TOPOLOGY;
    q.params = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "U|OOO:graph_topology", names,
                                     &q.sql, &q.params, &limit, &q.closed)) return NULL;
    if (api_limit(limit, &q.max_rows) < 0) return NULL;
    return api_dispatch(c, &q, NULL, NULL, NULL, NULL, NULL);
}

static PyObject *api_components(Connection *c, PyObject *args, PyObject *kwargs, enum api_kind kind)
{
    static char *names[] = {"sql", "mode", "params", "max_rows", "closures", NULL};
    static char *batch[] = {"sql", "pairs", "mode", "params", "max_rows", "closures", NULL};
    const char *mode = "weak";
    PyObject *input = NULL, *limit = Py_None;
    api_query_t q = {0};
    q.kind = kind;
    q.params = Py_None;
    if (kind == API_CONNECTED) {
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "UO|sOOO:graph_connected", batch,
                                         &q.sql, &input, &mode, &q.params, &limit, &q.closed)) return NULL;
    } else if (!PyArg_ParseTupleAndKeywords(args, kwargs, "U|sOOO:graph_components", names,
                                            &q.sql, &mode, &q.params, &limit, &q.closed)) return NULL;
    if (api_limit(limit, &q.max_rows) < 0) return NULL;
    if (!strcmp(mode, "weak")) q.mode = DB_GRAPH_WEAK;
    else if (!strcmp(mode, "strong")) q.mode = DB_GRAPH_STRONG;
    else { PyErr_SetString(PyExc_ValueError, "mode must be weak or strong"); return NULL; }
    return api_dispatch(c, &q, input, NULL, NULL, NULL, NULL);
}

#define GRAPH_METHOD(name, kind) \
    static PyObject *api_##name(Connection *c, PyObject *args, PyObject *kwargs) \
    { return api_components(c, args, kwargs, kind); }

GRAPH_METHOD(graph_components, API_LABELS)
GRAPH_METHOD(graph_component_sizes, API_SIZES)
GRAPH_METHOD(graph_component_count, API_COUNT)
GRAPH_METHOD(graph_connected, API_CONNECTED)
#undef GRAPH_METHOD

/* Consume one-shot iterators before borrowing the statement. A cap must
 * work even for an infinite iterator, independent of its length hint. */
static int api_ids(PyObject *input, size_t limit, const char *why, long **ids, size_t *n)
{
    size_t capacity = 0;
    PyObject *it = PyObject_GetIter(input), *item;
    long id, *grown;
    if (!it) return -1;
    while ((item = PyIter_Next(it)) != NULL) {
        if (*n == limit) {
            Py_DECREF(item);
            PyErr_SetString(PyExc_ValueError, why);
            break;
        }
        if (!PyLong_CheckExact(item)) {
            Py_DECREF(item);
            PyErr_SetString(PyExc_ValueError, "expected signed 32-bit graph IDs");
            break;
        }
        id = PyLong_AsLong(item);
        Py_DECREF(item);
        if (PyErr_Occurred() || id < DB_INTEGER_MIN || id > DB_INTEGER_MAX) {
            PyErr_SetString(PyExc_ValueError, "expected signed 32-bit graph IDs");
            break;
        }
        if (*n == capacity) {
            if (capacity > (size_t)PY_SSIZE_T_MAX / sizeof(long) / 2) { PyErr_NoMemory(); break; }
            capacity = capacity ? 2*capacity : 16;
            grown = PyMem_Realloc(*ids, capacity * sizeof(long));
            if (!grown) { PyErr_NoMemory(); break; }
            *ids = grown;
        }
        (*ids)[(*n)++] = id;
    }
    Py_DECREF(it);
    return PyErr_Occurred() ? -1 : 0;
}

static int api_bound(PyObject *value, size_t *out, const char *name)
{
    if (value == Py_None) { *out = (size_t)-1; return 0; }
    if (PyLong_CheckExact(value)) *out = PyLong_AsSize_t(value);
    if (PyLong_CheckExact(value) && !PyErr_Occurred()) return 0;
    PyErr_Format(PyExc_ValueError, "%s must fit an unsigned size", name);
    return -1;
}

static PyObject *api_nearest(Connection *c, api_query_t *q, PyObject *sources, PyObject *targets,
                             PyObject *source_limit, PyObject *target_limit)
{
    size_t i, max_sources;
    int compare = api_comparison(q->kind);
    PyObject *answer = NULL;
    if (check_open(c) < 0 || api_bound(source_limit, &max_sources, "max_sources") < 0 ||
        api_bound(target_limit, &q->options.max_targets, "max_targets") < 0) return NULL;
    if (q->kind == API_RISK) {
        if (source_limit == Py_None) max_sources = 100000;
        if (target_limit == Py_None) q->options.max_targets = 100000;
        if (targets == Py_None || !max_sources || !q->options.max_targets) {
            PyErr_SetString(PyExc_ValueError, "ranking needs explicit targets and positive source and target limits");
            return NULL;
        }
    }
    if ((q->options.paths || compare) && targets == Py_None) {
        PyErr_SetString(PyExc_ValueError, "paths and comparisons need explicit targets");
        return NULL;
    }
    if (api_ids(sources, max_sources, "graph exceeds max_sources", &q->sources, &q->source_count) < 0)
        goto done;
    if (targets != Py_None && api_ids(targets, q->options.max_targets, "graph exceeds max_targets",
                                     &q->targets, &q->target_count) < 0) goto done;
    if (check_open(c) < 0) goto done;
    if (!q->source_count || (targets != Py_None && !q->target_count)) {
        if (q->kind == API_RISK) {
            PyErr_SetString(PyExc_ValueError, "provide sources and targets");
            goto done;
        }
        answer = PyList_New((Py_ssize_t)q->target_count);
        if (answer) for (i = 0; i < q->target_count; ++i) {
            PyObject *item;
            if (compare) item = PyTuple_Pack(2, Py_None, Py_None);
            else { item = Py_None; Py_INCREF(item); }
            if (!item) { Py_CLEAR(answer); break; }
            PyList_SET_ITEM(answer, (Py_ssize_t)i, item);
        }
    } else answer = api_run(c, q, NULL);
done:
    PyMem_Free(q->sources);
    PyMem_Free(q->targets);
    return answer;
}

/* Native callers supply two immutable, sorted tuples. Convert all IDs
 * before borrowing a statement. No closure lists enter the SQL text. */
static int api_closure_ids(PyObject *items, long **ids, size_t *count)
{
    size_t i;
    if (!PyTuple_CheckExact(items)) {
        PyErr_SetString(PyExc_ValueError, "closure IDs must be tuples");
        return -1;
    }
    if (api_ids(items, (size_t)-1, "too many closure IDs", ids, count) < 0) return -1;
    for (i = 1; i < *count; ++i) if ((*ids)[i-1] >= (*ids)[i]) {
        PyErr_SetString(PyExc_ValueError, "expected sorted distinct graph closure IDs");
        return -1;
    }
    return 0;
}

static PyObject *api_dispatch(Connection *c, api_query_t *q, PyObject *input, PyObject *sources,
                              PyObject *targets, PyObject *source_limit, PyObject *target_limit)
{
    PyObject *answer = NULL;
    db_graph_closures_t closed = {0};
    long *vertices = NULL, *edges = NULL;
    if (q->closed && q->closed != Py_None) {
        if (!PyTuple_CheckExact(q->closed) || PyTuple_GET_SIZE(q->closed) != 2) {
            PyErr_SetString(PyExc_ValueError, "expected closures=(vertex_ids, edge_ids)");
            return NULL;
        }
        if (q->kind == API_RISK) {
            PyObject *vs = PyTuple_GET_ITEM(q->closed, 0), *es = PyTuple_GET_ITEM(q->closed, 1);
            if (!PyTuple_CheckExact(vs) || !PyTuple_CheckExact(es)) {
                PyErr_SetString(PyExc_ValueError, "candidate IDs must be tuples");
                return NULL;
            }
            if ((size_t)PyTuple_GET_SIZE(vs) > q->max_candidates ||
                (size_t)PyTuple_GET_SIZE(es) > q->max_candidates - (size_t)PyTuple_GET_SIZE(vs)) {
                PyErr_SetString(PyExc_ValueError, "too many candidates for max_candidates");
                return NULL;
            }
        }
        if (api_closure_ids(PyTuple_GET_ITEM(q->closed, 0), &vertices, &closed.vertex_count) < 0 ||
            api_closure_ids(PyTuple_GET_ITEM(q->closed, 1), &edges, &closed.edge_count) < 0)
            goto done;
        closed.vertices = vertices;
        closed.edges = edges;
        q->options.closures = &closed;
    } else if (api_comparison(q->kind)) {
        PyErr_SetString(PyExc_ValueError, "comparison requires closures");
        return NULL;
    }
    answer = sources ? api_nearest(c, q, sources, targets, source_limit, target_limit)
                     : api_run(c, q, input);
done:
    PyMem_Free(vertices);
    PyMem_Free(edges);
    return answer;
}

static PyObject *api_weighted(Connection *c, PyObject *args, PyObject *kwargs, enum api_kind kind)
{
    static char *names[] = {"sql", "pairs", "direction", "params", "max_cost", "max_rows",
                            "max_output_ids", "closures", NULL};
    static char *cost_names[] = {"sql", "pairs", "direction", "params", "max_cost", "max_rows", "closures", NULL};
    static char *risk_names[] = {"sql", "sources", "targets", "direction", "params", "max_cost",
                                 "max_rows", "max_sources", "max_targets", "candidates",
                                 "max_candidates", "max_work", NULL};
    static char *nearest_names[] = {"sql", "sources", "targets", "direction", "params", "max_cost",
                                    "max_rows", "max_sources", "max_targets", "closures", NULL};
    static char *path_names[] = {"sql", "sources", "targets", "direction", "params", "max_cost",
                                 "max_rows", "max_sources", "max_targets", "max_output_ids", "closures", NULL};
    PyObject *sources = NULL, *targets = Py_None, *source_limit = Py_None, *target_limit = Py_None;
    const char *way = "out";
    static char *from_names[] = {"sql", "start", "direction", "params", "max_cost", "max_rows", "closures", NULL};
    PyObject *input = NULL, *cost = Py_None, *limit = Py_None, *cap = Py_None, *start;
    api_query_t q = {0};
    unsigned long long n;
    q.kind = kind;
    q.params = Py_None;
    db_graph_route_options_init(&q.options);
    q.options.paths = kind == API_PATHS || kind == API_NEAREST_PATHS || kind == API_TWO_PATHS ||
                      kind == API_COMPARE_PATHS || kind == API_COMPARE_TWO_PATHS;
    if (kind == API_RISK) {
        PyObject *candidate_limit = NULL, *work_limit = NULL;
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "UOO|sOOOOOOOO:graph_closure_impacts", risk_names,
                                         &q.sql, &sources, &targets, &way, &q.params, &cost, &limit,
                                         &source_limit, &target_limit, &q.closed, &candidate_limit, &work_limit))
            return NULL;
        q.max_candidates = 256;
        q.max_work = 5000000;
        if ((candidate_limit && api_bound(candidate_limit, &q.max_candidates, "max_candidates") < 0) ||
            (work_limit && api_bound(work_limit, &q.max_work, "max_work") < 0)) return NULL;
        if (candidate_limit == Py_None || work_limit == Py_None || !q.max_candidates || !q.max_work) {
            PyErr_SetString(PyExc_ValueError, "max_candidates and max_work must be positive integers");
            return NULL;
        }
    } else if (kind == API_NEAREST || kind == API_TWO || kind == API_COMPARE || kind == API_COMPARE_TWO) {
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, kind == API_COMPARE_TWO ?
                                         "UOO|sOOOOOO:graph_compare_two_sources" : kind == API_COMPARE ?
                                         "UOO|sOOOOOO:graph_compare_sources" : kind == API_TWO ?
                                         "UO|OsOOOOOO:graph_nearest_two_sources" :
                                         "UO|OsOOOOOO:graph_nearest_sources", nearest_names,
                                         &q.sql, &sources, &targets, &way, &q.params, &cost, &limit,
                                         &source_limit, &target_limit, &q.closed)) return NULL;
    } else if (kind == API_NEAREST_PATHS || kind == API_TWO_PATHS || kind == API_COMPARE_PATHS || kind == API_COMPARE_TWO_PATHS) {
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, kind == API_COMPARE_TWO_PATHS ?
                                         "UOO|sOOOOOOO:graph_compare_two_paths" : kind == API_COMPARE_PATHS ?
                                         "UOO|sOOOOOOO:graph_compare_paths" : kind == API_TWO_PATHS ?
                                         "UOO|sOOOOOOO:graph_nearest_two_paths" :
                                         "UOO|sOOOOOOO:graph_nearest_paths", path_names,
                                         &q.sql, &sources, &targets, &way, &q.params, &cost, &limit,
                                         &source_limit, &target_limit, &cap, &q.closed)) return NULL;
    } else if (kind == API_FROM) {
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "UO|sOOOO:graph_costs_from", from_names,
                                         &q.sql, &start, &way, &q.params, &cost, &limit, &q.closed)) return NULL;
        if (PyLong_CheckExact(start)) q.start = PyLong_AsLong(start);
        if (!PyLong_CheckExact(start) || PyErr_Occurred() || q.start < DB_INTEGER_MIN || q.start > DB_INTEGER_MAX) {
            PyErr_SetString(PyExc_ValueError, "start must be a signed 32-bit integer");
            return NULL;
        }
    } else if (q.options.paths) {
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "UO|sOOOOO:graph_weighted_paths", names,
                                         &q.sql, &input, &way, &q.params, &cost, &limit, &cap, &q.closed)) return NULL;
    } else if (!PyArg_ParseTupleAndKeywords(args, kwargs, "UO|sOOOO:graph_weighted_costs", cost_names,
                                            &q.sql, &input, &way, &q.params, &cost, &limit, &q.closed)) return NULL;
    if (api_limit(limit, &q.options.max_rows) < 0) return NULL;
    if (kind == API_RISK && limit == Py_None) q.options.max_rows = 100000;
    if (!strcmp(way, "out")) q.options.direction = DB_GRAPH_OUT;
    else if (!strcmp(way, "in")) q.options.direction = DB_GRAPH_IN;
    else if (!strcmp(way, "either")) q.options.direction = DB_GRAPH_EITHER;
    else { PyErr_SetString(PyExc_ValueError, "direction must be out, in or either"); return NULL; }
    if (api_bound(cap, &q.options.max_output_ids, "max_output_ids") < 0) return NULL;
    if (cost != Py_None) {
        int overflow = 0;
        if (!PyLong_CheckExact(cost) || (PyLong_AsLongAndOverflow(cost, &overflow) < 0 && overflow <= 0)) {
            PyErr_SetString(PyExc_ValueError, "max_cost must be a nonnegative integer");
            return NULL;
        }
        n = PyLong_AsUnsignedLongLong(cost);
        if (PyErr_ExceptionMatches(PyExc_OverflowError)) PyErr_Clear(); /* exceeds every possible cost */
        else if (PyErr_Occurred()) return NULL;
        else {
            q.options.max_cost.high = (unsigned long)(n >> 32);
            q.options.max_cost.low = (unsigned long)(n & 0xffffffffUL);
        }
    }
    return api_dispatch(c, &q, input, sources, targets, source_limit, target_limit);
}

static PyObject *api_graph_closure_impacts(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_RISK);
}

static PyObject *api_graph_compare_sources(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_COMPARE);
}

static PyObject *api_graph_compare_paths(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_COMPARE_PATHS);
}

static PyObject *api_graph_compare_two_sources(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_COMPARE_TWO);
}

static PyObject *api_graph_nearest_two_sources(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_TWO);
}

static PyObject *api_graph_compare_two_paths(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_COMPARE_TWO_PATHS);
}

static PyObject *api_graph_nearest_two_paths(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_TWO_PATHS);
}

static PyObject *api_graph_nearest_sources(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_NEAREST);
}

static PyObject *api_graph_nearest_paths(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_NEAREST_PATHS);
}

static PyObject *api_graph_weighted_paths(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_PATHS);
}

static PyObject *api_graph_weighted_costs(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_COSTS);
}

static PyObject *api_graph_costs_from(Connection *c, PyObject *args, PyObject *kwargs)
{
    return api_weighted(c, args, kwargs, API_FROM);
}
