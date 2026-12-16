"""Weakly connected components of the visible SQL graph, on DSADB or SQLite."""

if __package__:
    from .graph_paths import DDL
else:
    from graph_paths import DDL


def _integer(value):
    if type(value) is not int or not -(2**31) <= value < 2**31:
        raise ValueError("graph IDs and endpoints must be signed 32-bit integers")
    return value


def component_labels(rows):
    """Label a four-column graph projection with each component's least vertex ID.

    Accept rows in any order, including a one-shot iterator. IDs must be unique
    within each kind. Only vertex rows create vertices.
    """
    parent = {}
    size = {}
    edge_ids = set()
    pending = []

    def find(v):
        while parent[v] != v:
            parent[v] = parent[parent[v]]
            v = parent[v]
        return v

    def join(a, b):
        a, b = find(a), find(b)
        if a == b:
            return
        if size[a] < size[b]:
            a, b = b, a
        parent[b] = a
        size[a] += size.pop(b)

    for kind, ident, src, dst in rows:
        ident = _integer(ident)
        if type(kind) is not int or kind not in (0, 1):
            raise ValueError("graph kind must be 0 or 1")
        if kind == 0:
            if ident in parent:
                raise ValueError("duplicate vertex ID")
            parent[ident] = ident
            size[ident] = 1
        else:
            if ident in edge_ids:
                raise ValueError("duplicate edge ID")
            edge_ids.add(ident)
            src, dst = _integer(src), _integer(dst)
            if src in parent and dst in parent:
                join(src, dst)
            elif src != dst:
                # A UNION ALL result need not deliver the vertices first.
                pending.append((src, dst))

    # A missing vertex cannot bridge two visible components, even if both
    # incident edges passed their own row policy.
    for src, dst in pending:
        if src in parent and dst in parent:
            join(src, dst)

    # Internal roots depend on union order. Sorted iteration sees each
    # component's canonical label first, independent of edge or vertex order.
    labels = {}
    return [(v, labels.setdefault(find(v), v)) for v in sorted(parent)]


def weakly_connected_components(connection, *, edge_tag=None, min_weight=None, max_rows=None, closures=None):
    """Return sorted (vertex, component minimum) pairs from one SQL read view."""
    if __package__:
        from ._graph_input import topology_rows
    else:
        from _graph_input import topology_rows
    return component_labels(topology_rows(connection, edge_tag, min_weight, max_rows, closures))


if __name__ == "__main__":
    import argparse
    from contextlib import closing

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", choices=("sqlite", "dsadb"), default="sqlite")
    if parser.parse_args().engine == "dsadb":
        import dsadb
        connection = dsadb.connect()
    else:
        import sqlite3
        connection = sqlite3.connect(":memory:")
    with closing(connection) as db:
        for statement in DDL:
            db.execute(statement)
        db.execute("INSERT INTO graph_vertex VALUES (-3,'A'),(0,'B'),(7,'C'),(12,'D')")
        db.execute("""INSERT INTO graph_edge VALUES
            (1,0,-3,'rail',4),(2,0,7,'bus',3),(3,7,99,'rail',6),(4,99,12,'rail',5)""")
        print("All edges", weakly_connected_components(db))
        print("Rail only", weakly_connected_components(db, edge_tag="rail"))
