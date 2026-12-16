"""Minimum-cost paths with exact integer weights over a single SQL read view."""
from collections import Counter, deque
from sys import maxsize
from heapq import heapify, heappop, heappush
from typing import NamedTuple, Optional

if __package__:
    from .graph_components import _integer
    from ._graph_input import closure_options, graph_pairs, graph_projection, graph_rows, native_method, visible
    from .graph_paths import DDL
else:
    from graph_components import _integer
    from _graph_input import closure_options, graph_pairs, graph_projection, graph_rows, native_method, visible
    from graph_paths import DDL


class Route(NamedTuple):
    cost: int
    ids: tuple


class Nearest(NamedTuple):
    vertex: int
    source: int
    cost: int
    hops: int


class NearestPair(NamedTuple):
    primary: Nearest
    backup: Optional[Nearest]


class RoutePair(NamedTuple):
    primary: Route
    backup: Optional[Route]


class Change(NamedTuple):
    before: Optional[Nearest]
    after: Optional[Nearest]


class PathChange(NamedTuple):
    before: Optional[Route]
    after: Optional[Route]


class BackupChange(NamedTuple):
    before: Optional[NearestPair]
    after: Optional[NearestPair]


class BackupPathChange(NamedTuple):
    before: Optional[RoutePair]
    after: Optional[RoutePair]


def _read(connection, edge_tag, min_weight, max_rows, closures=None):
    rows = graph_rows(connection, edge_tag, min_weight, max_rows, weighted=True)
    vertices, edges = visible(rows, weighted=True, closures=closures)
    graph = {v: [] for v in vertices}
    for eid, a, b, weight in edges:
        if weight is None:
            continue
        if type(weight) is not int or not 0 <= weight < 2**31:
            raise ValueError("weighted paths need nonnegative signed 32-bit edge weights")
        graph[a].append((eid, b, weight))
    return graph


def _orient(graph, direction, reverse):
    if (direction == "out" and not reverse) or (direction == "in" and reverse):
        return graph
    adj = {v: [] for v in graph}
    for a, edges in graph.items():
        for eid, b, weight in edges:
            adj[b].append((eid, a, weight))
            if direction == "either" and a != b:
                adj[a].append((eid, b, weight))
    return adj


def _search(adj, roots, goals, limit, backwards):
    # Every edge strictly increases (cost, hops), including a zero-cost edge.
    # All optimal predecessors are settled before their destination.
    pending = None if goals is None else set(goals)
    dist = {v: (0, 0, v) for v in roots}
    links = {}
    queue = [(0, 0, v, v) for v in dist]
    heapify(queue)
    while queue and (pending is None or pending):
        cost, hops, source, v = heappop(queue)
        if dist[v] != (cost, hops, source):
            continue
        if pending is not None:
            pending.discard(v)
            if not pending:
                break
        for eid, w, weight in adj[v]:
            step = cost + weight, hops + 1, source
            if limit is not None and step[0] > limit:
                continue
            prev = dist.get(w)
            if prev is None or step < prev:
                dist[w] = step
                heappush(queue, (*step, w))
                if backwards:
                    links[w] = (eid, v)
            elif backwards and step == prev and eid < links[w][0]:
                # In a reverse search this is the first edge of the path.
                links[w] = (eid, v)
    return dist, links


def _forward_links(adj, roots, goals, dist):
    # A BFS over optimal edges, visiting siblings in edge-ID order, discovers
    # the least edge sequence first. No path tuples are stored in the heap.
    pending = {v for v in goals if v in dist and dist[v][1]}
    queue = deque(roots)
    links = {}
    while pending and queue:
        v = queue.popleft()
        cost, hops, source = dist[v]
        for eid, w, weight in adj[v]:
            if w not in links and dist.get(w) == (cost + weight, hops + 1, source):
                links[w] = (eid, v)
                queue.append(w)
                pending.discard(w)
    return links


def _validate(direction, max_cost):
    if direction not in ("out", "in", "either"):
        raise ValueError("direction must be out, in or either")
    if max_cost is not None and (type(max_cost) is not int or max_cost < 0):
        raise ValueError("max_cost must be a nonnegative integer")


def costs_from(connection, start, *, direction="out", edge_tag=None, min_weight=None,
               max_cost=None, max_rows=None, backend="auto", closures=None):
    """All reachable (vertex, minimum cost) pairs, sorted by signed vertex ID."""
    _validate(direction, max_cost)
    start = _integer(start)
    native = native_method(connection, "graph_costs_from", backend, closures)
    if native is not None:
        sql, params = graph_projection(edge_tag, min_weight, max_rows, weighted=True)
        return native(sql, start, direction=direction, params=params, max_cost=max_cost, max_rows=max_rows,
                      **closure_options(closures))
    graph = _read(connection, edge_tag, min_weight, max_rows, closures)
    if start not in graph:
        return []
    dist, _ = _search(_orient(graph, direction, False), [start], None, max_cost, False)
    return [(v, dist[v][0]) for v in graph if v in dist]


def _cap(value, name):
    if value is not None and (type(value) is not int or not 0 <= value <= 2 * maxsize + 1):
        raise ValueError(f"{name} must fit an unsigned size")


def _ids(values, cap, name):
    _cap(cap, name)
    ids = []
    for value in values:
        if len(ids) == cap:
            raise ValueError(f"graph exceeds {name}")
        ids.append(_integer(value))
    return ids


def _two_search(adj, roots, goals, limit):
    # Settle once per (vertex, source), at most twice per vertex. A third
    # source cannot become first or second by following the same suffix.
    pending = None if goals is None else set(goals)
    need = min(2, len(roots))
    ranked = {}
    queue = [(0, 0, v, v) for v in roots]
    heapify(queue)
    while queue and (pending is None or pending):
        cost, hops, source, v = heappop(queue)
        if v not in ranked:
            ranked[v] = {}
        row = ranked[v]
        if source in row or len(row) == need:
            continue
        row[source] = (cost, hops)
        if pending is not None and len(row) == need:
            pending.discard(v)
            if not pending:
                break
        for _, w, weight in adj[v]:
            if limit is not None and cost + weight > limit:
                continue
            other = ranked.get(w)
            if other and (source in other or len(other) == need):
                continue
            heappush(queue, (cost + weight, hops + 1, source, w))
    return ranked


def _two_links(adj, roots, goals, ranked):
    # Walk only optimal edges for the same source. A winning backup
    # path may pass through a different source at an intermediate vertex.
    pending = {(v, s) for v in goals for s, (_, h) in ranked.get(v, {}).items() if h}
    queue = deque((s, s) for s in roots)
    ordered, links = set(), {}
    while pending and queue:
        v, source = queue.popleft()
        if source not in ranked.get(v, {}):
            continue
        cost, hops = ranked[v][source]
        if v not in ordered:
            adj[v].sort()
            ordered.add(v)
        for eid, w, weight in adj[v]:
            key = w, source
            if key in links or ranked.get(w, {}).get(source) != (cost + weight, hops + 1):
                continue
            links[key] = eid, v
            queue.append(key)
            pending.discard(key)
    return links


def _two_answers(adj, roots, goals, targets, paths, max_cost, max_targets, max_output_ids):
    ranked = _two_search(adj, roots, goals, max_cost)
    if targets is None:
        if max_targets is not None and len(ranked) > max_targets:
            raise ValueError("graph exceeds max_targets")
        targets = sorted(ranked)
    if paths:
        if max_output_ids is not None:
            size = sum(2*hops+1 for v in targets for _, hops in ranked.get(v, {}).values())
            if size > max_output_ids:
                raise ValueError("graph exceeds max_output_ids")
        links = _two_links(adj, roots, goals, ranked)
    pair = RoutePair if paths else NearestPair
    result = []
    for v in targets:
        if v not in ranked:
            result.append(None)
            continue
        entries = []
        for source, (cost, hops) in ranked[v].items():
            if not paths:
                entries.append(Nearest(v, source, cost, hops))
                continue
            node, ids = v, [v]
            while node != source:
                edge, node = links[node, source]
                ids.extend((edge, node))
            entries.append(Route(cost, tuple(reversed(ids))))
        result.append(pair(entries[0], entries[1] if len(entries) == 2 else None))
    return result


def _nearest(connection, sources, targets, paths, direction, edge_tag, min_weight,
             max_cost, max_rows, max_sources, max_targets, max_output_ids, backend, closures,
             two=False, compare=False):
    _validate(direction, max_cost)
    _cap(max_output_ids, "max_output_ids")
    _cap(max_targets, "max_targets")
    if (paths or compare) and targets is None:
        raise ValueError("paths and comparisons need explicit targets")
    if compare and closures is None:
        raise ValueError("comparison needs a Closures object")
    if type(two) is not bool:
        raise ValueError("backup must be a boolean")
    prefix = "graph_nearest_two_" if two else "graph_nearest_"
    if compare:
        prefix = "graph_compare_two_" if two else "graph_compare_"
    native = native_method(connection, prefix + ("paths" if paths else "sources"), backend, closures)
    change = (BackupPathChange if paths else BackupChange) if two else (PathChange if paths else Change)
    sources = _ids(sources, max_sources, "max_sources")
    if targets is not None:
        targets = _ids(targets, max_targets, "max_targets")
        if not targets:
            return []
    if not sources:
        if compare:
            return [change(None, None)] * len(targets)
        return [] if targets is None else [None] * len(targets)
    if native is not None:
        sql, params = graph_projection(edge_tag, min_weight, max_rows, weighted=True)
        options = dict(direction=direction, params=params, max_rows=max_rows,
                       max_cost=max_cost, max_targets=max_targets, **closure_options(closures))
        if paths:
            options["max_output_ids"] = max_output_ids
        rows = native(sql, sources, targets, **options)
        record = Route if paths else Nearest
        pair = RoutePair if paths else NearestPair

        def decode(row):
            if row is None:
                return None
            if two:
                return pair(record(*row[0]), None if row[1] is None else record(*row[1]))
            return record(*row)

        if compare:
            return [change(decode(a), decode(b)) for a, b in rows]
        if two:
            return [decode(row) for row in rows]
        return [None if row is None else record(*row) for row in rows]

    graph = _read(connection, edge_tag, min_weight, max_rows, None if compare else closures)
    if compare:
        before = _nearest_rows(graph, sources, targets, paths, direction, max_cost, max_targets,
                               max_output_ids, two)
        if max_output_ids is not None:
            routes = (r for pair in before if pair for r in pair) if two else before
            max_output_ids -= sum(len(route.ids) for route in routes if route is not None)
        for v in closures.vertices:
            graph.pop(v, None)
        blocked = set(closures.edges)
        for v, edges in graph.items():
            graph[v] = [e for e in edges if e[0] not in blocked and e[1] in graph]
        after = _nearest_rows(graph, sources, targets, paths, direction, max_cost, max_targets,
                              max_output_ids, two)
        return [change(a, b) for a, b in zip(before, after)]
    return _nearest_rows(graph, sources, targets, paths, direction, max_cost, max_targets,
                         max_output_ids, two)


def _nearest_rows(graph, sources, targets, paths, direction, max_cost, max_targets, max_output_ids, two):
    roots = {v for v in sources if v in graph}
    if not roots:
        return [] if targets is None else [None] * len(targets)
    goals = None if targets is None else {v for v in targets if v in graph}
    adj = _orient(graph, direction, False)
    if two:
        return _two_answers(adj, roots, goals, targets, paths, max_cost, max_targets, max_output_ids)
    dist, _ = _search(adj, roots, goals, max_cost, False)
    if targets is None:
        if max_targets is not None and len(dist) > max_targets:
            raise ValueError("graph exceeds max_targets")
        targets = (v for v in graph if v in dist)
    if paths:
        if max_output_ids is not None and sum(2*dist[v][1]+1 for v in targets if v in dist) > max_output_ids:
            raise ValueError("graph exceeds max_output_ids")
        for edges in adj.values():
            edges.sort()
        links = _forward_links(adj, roots, goals, dist)
    rows = []
    for v in targets:
        if v not in dist:
            rows.append(None)
            continue
        cost, hops, source = dist[v]
        if not paths:
            rows.append(Nearest(v, source, cost, hops))
            continue
        ids = [v]
        while v != source:
            eid, v = links[v]
            ids.extend((eid, v))
        rows.append(Route(cost, tuple(reversed(ids))))
    return rows


def nearest_sources(connection, sources, targets=None, *, direction="out", edge_tag=None,
                    min_weight=None, max_cost=None, max_rows=None, max_sources=None,
                    max_targets=None, backend="auto", closures=None):
    """Nearest(vertex, source, cost, hops) for reachable vertices or per requested target."""
    return _nearest(connection, sources, targets, False, direction, edge_tag, min_weight,
                    max_cost, max_rows, max_sources, max_targets, None, backend, closures)


def nearest_paths(connection, sources, targets, *, direction="out", edge_tag=None,
                  min_weight=None, max_cost=None, max_rows=None, max_sources=None,
                  max_targets=None, max_output_ids=None, backend="auto", closures=None):
    """Return one cheapest Route from a winning source or None per explicit target."""
    return _nearest(connection, sources, targets, True, direction, edge_tag, min_weight,
                    max_cost, max_rows, max_sources, max_targets, max_output_ids, backend, closures)


def nearest_two_sources(connection, sources, targets=None, *, direction="out", edge_tag=None,
                        min_weight=None, max_cost=None, max_rows=None, max_sources=None,
                        max_targets=None, backend="auto", closures=None):
    """NearestPair(primary, backup) per reachable vertex or per explicit target.

    The two sources are distinct. A missing backup is None. A target with
    no primary gives None. Each source vertex remains open for traversal.
    """
    return _nearest(connection, sources, targets, False, direction, edge_tag, min_weight,
                    max_cost, max_rows, max_sources, max_targets, None, backend, closures, two=True)


def nearest_two_paths(connection, sources, targets, *, direction="out", edge_tag=None,
                      min_weight=None, max_cost=None, max_rows=None, max_sources=None,
                      max_targets=None, max_output_ids=None, backend="auto", closures=None):
    """RoutePair(primary, backup) or None per explicit target, sharing one ID cap."""
    return _nearest(connection, sources, targets, True, direction, edge_tag, min_weight,
                    max_cost, max_rows, max_sources, max_targets, max_output_ids, backend, closures, two=True)


def compare_sources(connection, sources, targets, *, closures, direction="out", edge_tag=None,
                    min_weight=None, max_cost=None, max_rows=None, max_sources=None,
                    max_targets=None, backend="auto", backup=False):
    """One Change per target, or BackupChange with two distinct sources per side."""
    return _nearest(connection, sources, targets, False, direction, edge_tag, min_weight,
                    max_cost, max_rows, max_sources, max_targets, None, backend, closures, two=backup, compare=True)


def compare_paths(connection, sources, targets, *, closures, direction="out", edge_tag=None,
                  min_weight=None, max_cost=None, max_rows=None, max_sources=None,
                  max_targets=None, max_output_ids=None, backend="auto", backup=False):
    """PathChange or BackupPathChange with one ID cap covering both scenarios."""
    return _nearest(connection, sources, targets, True, direction, edge_tag, min_weight,
                    max_cost, max_rows, max_sources, max_targets, max_output_ids, backend,
                    closures, two=backup, compare=True)


def _batch(connection, pairs, direction, edge_tag, min_weight, max_cost, max_rows, paths,
           backend, max_pairs, max_output_ids=None, closures=None):
    _validate(direction, max_cost)
    _cap(max_output_ids, "max_output_ids")
    native = native_method(connection, "graph_weighted_paths" if paths else "graph_weighted_costs", backend, closures)
    requests = graph_pairs(pairs, max_pairs)
    if not requests:
        return []
    if native is not None:
        sql, params = graph_projection(edge_tag, min_weight, max_rows, weighted=True)
        options = dict(direction=direction, params=params, max_rows=max_rows, max_cost=max_cost,
                       **closure_options(closures))
        if not paths:
            return native(sql, requests, **options)
        rows = native(sql, requests, max_output_ids=max_output_ids, **options)
        return [None if row is None else Route(*row) for row in rows]
    graph = _read(connection, edge_tag, min_weight, max_rows, closures)
    multiplicity = Counter(requests) if max_output_ids is not None else None
    remaining = max_output_ids

    def reserve(pair, size):
        nonlocal remaining
        if remaining is not None:
            remaining -= size * multiplicity[pair]
            if remaining < 0:
                raise ValueError("graph exceeds max_output_ids")

    jobs = {(a, b) for a, b in requests if a in graph and b in graph and a != b}
    reverse = len({b for a, b in jobs}) < len({a for a, b in jobs})
    groups = {}
    for a, b in jobs:
        root, goal = (b, a) if reverse else (a, b)
        groups.setdefault(root, []).append(goal)
    answers = {}
    for a, b in requests:
        if a == b and a in graph and (a, b) not in answers:
            reserve((a, b), 1)
            answers[a, b] = Route(0, (a,)) if paths else 0
    if groups:
        adj = _orient(graph, direction, reverse)
        del graph
        if paths and not reverse:
            for edges in adj.values():
                edges.sort()
        for root, goals in groups.items():
            dist, links = _search(adj, [root], goals, max_cost, paths and reverse)
            if paths and not reverse:
                links = _forward_links(adj, [root], goals, dist)
            for goal in goals:
                if goal not in dist:
                    continue
                key = (goal, root) if reverse else (root, goal)
                cost = dist[goal][0]
                if not paths:
                    answers[key] = cost
                    continue
                reserve(key, 2 * dist[goal][1] + 1)
                ids, v = [goal], goal
                while v != root:
                    eid, v = links[v]
                    ids.extend((eid, v))
                if not reverse:
                    ids.reverse()
                answers[key] = Route(cost, tuple(ids))
    return [answers.get(pair) for pair in requests]


def cheapest_paths(connection, pairs, *, direction="out", edge_tag=None,
                   min_weight=None, max_cost=None, max_rows=None, max_output_ids=None,
                   max_pairs=None, backend="auto", closures=None):
    """Return Route(cost, ids) or None in request order, retaining duplicates."""
    return _batch(connection, pairs, direction, edge_tag, min_weight, max_cost, max_rows, True,
                  backend, max_pairs, max_output_ids, closures)


def cheapest_path(connection, start, target, *, direction="out", edge_tag=None,
                  min_weight=None, max_cost=None, max_rows=None, max_output_ids=None,
                  backend="auto", closures=None):
    """Minimize cost, then hops, then the signed edge-ID sequence."""
    return cheapest_paths(connection, [(start, target)], direction=direction, edge_tag=edge_tag,
                          min_weight=min_weight, max_cost=max_cost, max_rows=max_rows,
                          max_output_ids=max_output_ids, backend=backend, closures=closures)[0]


def minimum_costs(connection, pairs, *, direction="out", edge_tag=None,
                  min_weight=None, max_cost=None, max_rows=None, max_pairs=None, backend="auto", closures=None):
    """Return minimum costs or None, avoiding route construction."""
    return _batch(connection, pairs, direction, edge_tag, min_weight, max_cost, max_rows, False, backend,
                  max_pairs, closures=closures)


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
        db.execute("INSERT INTO graph_vertex VALUES(1,'A'),(2,'B'),(3,'C')")
        db.execute("""INSERT INTO graph_edge VALUES(7,1,3,'rail',20),
            (8,1,2,'rail',3),(9,2,3,'rail',2),(10,1,3,'air',4)""")
        print(cheapest_path(db, 1, 3, edge_tag="rail"))
        print(minimum_costs(db, [(1, 3), (2, 3), (3, 1)]))
