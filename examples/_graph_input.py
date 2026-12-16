"""SQL read boundaries shared by the standalone analytics helpers."""
if __package__:
    from .graph_closures import closure_options
    from .graph_components import _integer
    from .graph_paths import _projection
else:
    from graph_closures import closure_options
    from graph_components import _integer
    from graph_paths import _projection


def graph_projection(edge_tag, min_weight, max_rows, *, weighted=False):
    """Select one graph, optionally asking SQL for one extra row to detect overflow."""
    if weighted:
        sql = ("SELECT 0 AS kind,id,CAST(NULL AS INTEGER) AS src,CAST(NULL AS INTEGER) AS dst,"
               "CAST(NULL AS INTEGER) AS weight FROM graph_vertex "
               "UNION ALL SELECT 1,id,src,dst,weight FROM graph_edge")
        filters, params = [], []
        if edge_tag is not None:
            filters.append("tag=?")
            params.append(edge_tag)
        if min_weight is not None:
            filters.append("weight>=?")
            params.append(min_weight)
        if filters:
            sql += " WHERE " + " AND ".join(filters)
    else:
        sql, params = _projection(edge_tag, min_weight)
    if max_rows is None:
        return sql, params
    if type(max_rows) is not int or not 1 <= max_rows < 2**31 - 1:
        raise ValueError("max_rows must be in 1..2147483646")
    sql = "SELECT * FROM (" + sql + ") AS visible_graph LIMIT ?"
    return sql, [*params, max_rows+1]


def graph_rows(connection, edge_tag, min_weight, max_rows, *, weighted=False):
    """Read the selected graph once on the current connection."""
    sql, params = graph_projection(edge_tag, min_weight, max_rows, weighted=weighted)
    rows = connection.execute(sql, params)
    if max_rows is None:
        return rows
    if not isinstance(rows, list):
        rows = list(rows)
    if len(rows) > max_rows:
        raise ValueError("graph exceeds max_rows, no partial result produced")
    return rows


def visible(rows, *, weighted=False, closures=None):
    """Validate identities before filtering edges. The input may be interleaved."""
    vertices, edges = set(), {}
    for row in rows:
        if weighted:
            kind, ident, src, dst, weight = row
        else:
            kind, ident, src, dst = row
        ident = _integer(ident)
        if type(kind) is not int or kind not in (0, 1):
            raise ValueError("graph kind must be 0 or 1")
        if kind == 0:
            if ident in vertices:
                raise ValueError("duplicate vertex ID")
            vertices.add(ident)
        else:
            if ident in edges:
                raise ValueError("duplicate edge ID")
            a, b = _integer(src), _integer(dst)
            edges[ident] = (a, b, weight) if weighted else (a, b)
    if closures:
        vertices.difference_update(closures.vertices)
        for eid in closures.edges:
            edges.pop(eid, None)
    # Endpoints can arrive after their edges. Never create an implicit vertex.
    return sorted(vertices), ((eid, *edge) for eid, edge in edges.items()
                              if edge[0] in vertices and edge[1] in vertices)


def filtered_topology(rows, closures):
    """Filter one already bounded, unweighted projection without a second SQL read."""
    if not closures:
        return rows
    vertices, edges = visible(rows, closures=closures)
    result = [(0, v, None, None) for v in vertices]
    result.extend((1, eid, src, dst) for eid, src, dst in edges)
    return result


def topology_rows(connection, edge_tag, min_weight, max_rows, closures=None):
    closure_options(closures)
    return filtered_topology(graph_rows(connection, edge_tag, min_weight, max_rows), closures)


def graph_pairs(pairs, max_pairs):
    """Stop at the first excess request, before SQL or result allocation."""
    if max_pairs is None:
        return [(_integer(a), _integer(b)) for a, b in pairs]
    if type(max_pairs) is not int or max_pairs < 0:
        raise ValueError("max_pairs must be a nonnegative integer")
    requests = []
    for index, pair in enumerate(pairs):
        if index == max_pairs:
            raise ValueError("graph exceeds max_pairs")
        a, b = pair
        requests.append((_integer(a), _integer(b)))
    return requests


def native_method(connection, name, backend, closures=None):
    closure_options(closures)
    if backend not in ("auto", "native", "python"):
        raise ValueError("backend must be auto, native or python")
    method = None if backend == "python" else getattr(connection, name, None)
    # Earlier graph modules understand the other keywords but lack closures.
    if closures is not None and not hasattr(connection, "graph_compare_sources"):
        method = None
    if backend == "native" and method is None:
        raise RuntimeError("native graph methods require the compiled dsadb module")
    return method
