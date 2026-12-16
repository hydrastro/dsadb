"""A bounded graph pattern compiled to one ordinary SQL query.

Use DDL on an empty database or provide views with the same columns.
Only the hop count and closed choices affect SQL text. All data is bound.
"""
DDL = (
    "CREATE TABLE graph_vertex(id INTEGER PRIMARY KEY, tag TEXT)",
    "CREATE TABLE graph_edge(id INTEGER PRIMARY KEY, src INTEGER NOT NULL, "
    "dst INTEGER NOT NULL, tag TEXT, weight INTEGER)",
)


def path_query(start, lo=1, hi=3, *, direction="out", mode="walk",
               edge_tag=None, target_tag=None, min_weight=None):
    """Return one statement and its positional parameters for the hop interval."""
    if type(lo) is not int or type(hi) is not int or not 0 <= lo <= hi <= 3:
        raise ValueError("expected integer hop bounds 0 <= lo <= hi <= 3")
    if direction not in ("out", "in", "either") or mode not in ("walk", "trail", "acyclic"):
        raise ValueError("unknown traversal direction or repetition rule")
    parts, params = [], []
    for hops in range(lo, hi + 1):
        columns = [f"{hops} AS hops", "v0.id AS vertex0"]
        joins = ["graph_vertex v0"]
        conditions = ["v0.id = ?"]
        params.append(start)
        for i in range(1, hi + 1):
            if i > hops:
                columns.extend([f"CAST(NULL AS INT) AS edge{i}", f"CAST(NULL AS INT) AS vertex{i}"])
                continue
            prev, edge, vertex = f"v{i - 1}.id", f"e{i}", f"v{i}"
            columns.extend([f"{edge}.id AS edge{i}", f"{vertex}.id AS vertex{i}"])
            if direction == "either":
                # One physical join match for a loop, even when both endpoints agree.
                on = f"({edge}.src = {prev} OR {edge}.dst = {prev})"
                dest = f"CASE WHEN {edge}.src = {prev} THEN {edge}.dst ELSE {edge}.src END"
            else:
                src, dst = ("src", "dst") if direction == "out" else ("dst", "src")
                on, dest = f"{edge}.{src} = {prev}", f"{edge}.{dst}"
            joins.extend([f"JOIN graph_edge {edge} ON {on}", f"JOIN graph_vertex {vertex} ON {vertex}.id = {dest}"])
            if edge_tag is not None:
                conditions.append(f"{edge}.tag = ?")
                params.append(edge_tag)
            if min_weight is not None:
                conditions.append(f"{edge}.weight >= ?")
                params.append(min_weight)
            if mode == "trail":
                conditions.extend(f"{edge}.id <> e{j}.id" for j in range(1, i))
            elif mode == "acyclic":
                conditions.extend(f"{vertex}.id <> v{j}.id" for j in range(i))
        if target_tag is not None:
            conditions.append(f"v{hops}.tag = ?")
            params.append(target_tag)
        parts.append(f"SELECT {', '.join(columns)} FROM {' '.join(joins)} WHERE {' AND '.join(conditions)}")
    return " UNION ALL ".join(parts), tuple(params)


def paths(connection, *args, **kwargs):
    """Return alternating vertex/edge IDs, shortest first with stable ties."""
    sql, params = path_query(*args, **kwargs)
    rows = connection.execute(sql, params)
    result = [tuple(row[1:2 + 2 * row[0]]) for row in rows]
    return sorted(result, key=lambda path: (len(path), path))


def _projection(edge_tag, min_weight):
    sql = ("SELECT 0 AS kind,id,CAST(NULL AS INTEGER) AS src,CAST(NULL AS INTEGER) AS dst "
           "FROM graph_vertex UNION ALL SELECT 1,id,src,dst FROM graph_edge")
    filters, params = [], []
    if edge_tag is not None:
        filters.append("tag=?")
        params.append(edge_tag)
    if min_weight is not None:
        filters.append("weight>=?")
        params.append(min_weight)
    if filters:
        sql += " WHERE " + " AND ".join(filters)
    return sql, params


def shortest_path(connection, start, target, *, direction="out", max_hops=None,
                  edge_tag=None, min_weight=None):
    """Minimum hops using the native DSADB BFS. Weight is a filter, never a cost."""
    sql, params = _projection(edge_tag, min_weight)
    return connection.graph_shortest_path(sql, start, target, direction=direction,
                                          max_hops=max_hops, params=params)


def shortest_paths(connection, pairs, *, direction="out", max_hops=None,
                   edge_tag=None, min_weight=None):
    """One visible graph, one search per distinct start, answers in pair order."""
    sql, params = _projection(edge_tag, min_weight)
    return connection.graph_shortest_paths(sql, pairs, direction=direction,
                                           max_hops=max_hops, params=params)


def distances(connection, pairs, *, direction="out", max_hops=None,
              edge_tag=None, min_weight=None):
    """Minimum hops or None in pair order, with no route materialization."""
    sql, params = _projection(edge_tag, min_weight)
    return connection.graph_distances(sql, pairs, direction=direction,
                                      max_hops=max_hops, params=params)
