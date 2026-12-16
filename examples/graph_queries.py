"""Weak and strong component queries on a single SQL read view."""
from collections import Counter

if __package__:
    from ._graph_input import closure_options, graph_pairs, graph_projection, native_method, topology_rows
    from .graph_components import component_labels
    from .graph_dependencies import strong_labels
else:
    from _graph_input import closure_options, graph_pairs, graph_projection, native_method, topology_rows
    from graph_components import component_labels
    from graph_dependencies import strong_labels


def _query(connection, method, requests, *, mode="weak", edge_tag=None,
           min_weight=None, max_rows=None, backend="auto", closures=None):
    if mode not in ("weak", "strong"):
        raise ValueError("mode must be weak or strong")
    native = native_method(connection, method, backend, closures)
    if requests is not None and not requests:
        return []
    if native is not None:
        sql, params = graph_projection(edge_tag, min_weight, max_rows)
        args = (sql, requests) if requests is not None else (sql,)
        return native(*args, mode=mode, params=params, max_rows=max_rows, **closure_options(closures))
    rows = topology_rows(connection, edge_tag, min_weight, max_rows, closures)
    labels = (strong_labels if mode == "strong" else component_labels)(rows)
    if method == "graph_components":
        return labels
    if method == "graph_component_count":
        return sum(v == label for v, label in labels)
    if method == "graph_component_sizes":
        return sorted(Counter(label for _, label in labels).items())
    by_id = dict(labels)
    return [by_id[a] == by_id[b] if a in by_id and b in by_id else None for a, b in requests]


def components(connection, **options):
    """Sorted (vertex, least vertex in its component) pairs."""
    return _query(connection, "graph_components", None, **options)


def component_sizes(connection, **options):
    """Sorted (least vertex, number of members) pairs."""
    return _query(connection, "graph_component_sizes", None, **options)


def component_count(connection, **options):
    """Count components, including isolated vertices."""
    return _query(connection, "graph_component_count", None, **options)


def connected(connection, pairs, *, max_pairs=None, **options):
    """One bool per pair or None if either vertex is absent from the view."""
    return _query(connection, "graph_connected", graph_pairs(pairs, max_pairs), **options)
