"""Directed components, dependency ordering and cycle explanations on a SQL graph."""
from collections import deque
from typing import NamedTuple

if __package__:
    from ._graph_input import topology_rows, visible
    from .graph_paths import DDL
else:
    from _graph_input import topology_rows, visible
    from graph_paths import DDL


class DependencyPlan(NamedTuple):
    """Immutable IDs for one SQL view. An edge goes from prerequisite to consumer."""
    labels: tuple
    arcs: tuple
    component_layers: tuple
    cycles: tuple
    blocked: tuple
    runnable_layers: tuple

    @property
    def order(self):
        """Return a complete topological order, or None if any cycle exists."""
        if self.cycles:
            return None
        return tuple(v for layer in self.runnable_layers for v in layer)


def _directed(rows):
    vertices, edges = visible(rows)
    out = {v: [] for v in vertices}
    back = {v: [] for v in vertices}
    for eid, a, b in edges:
        out[a].append((eid, b))
        back[b].append(a)
    return out, back


def _scc(out, back):
    # Iterative Kosaraju. Keep the current iterator per active vertex so that
    # a cross edge cannot cause an unvisited sibling to finish too early.
    seen, finish = set(), []
    for root in out:
        if root in seen:
            continue
        seen.add(root)
        stack = [(root, iter(out[root]))]
        while stack:
            v, edges = stack[-1]
            for _, nxt in edges:
                if nxt not in seen:
                    seen.add(nxt)
                    stack.append((nxt, iter(out[nxt])))
                    break
            else:
                finish.append(v)
                stack.pop()

    labels = {}
    seen.clear()
    for root in reversed(finish):
        if root in seen:
            continue
        group = [root]
        seen.add(root)
        for v in group:
            for prev in back[v]:
                if prev not in seen:
                    group.append(prev)
                    seen.add(prev)
        label = min(group)
        for v in group:
            labels[v] = label
    return labels


def strong_labels(rows):
    """Return sorted (vertex, least mutually reachable vertex) pairs."""
    out, back = _directed(rows)
    labels = _scc(out, back)
    return [(v, labels[v]) for v in out]


def strongly_connected_components(connection, *, edge_tag=None, min_weight=None, max_rows=None, closures=None):
    """Label one visible SQL graph, including isolated vertices."""
    return strong_labels(topology_rows(connection, edge_tag, min_weight, max_rows, closures))


def _witness(root, labels, out, back):
    # One reverse BFS inside the SCC gives each vertex's distance back to
    # the anchor. Descending that distance rules out loops during recovery.
    distance = {root: 0}
    queue = deque([root])
    while queue:
        v = queue.popleft()
        for prev in back[v]:
            if labels[prev] == root and prev not in distance:
                distance[prev] = distance[v] + 1
                queue.append(prev)
    path, v = [root], root
    while True:
        _, eid, v = min((distance[w], edge, w) for edge, w in out[v] if w in distance)
        path.extend((eid, v))
        if v == root:
            return tuple(path)


def plan_rows(rows):
    """Compute one condensation DAG and distinguish runnable, cyclic and blocked tasks."""
    out, back = _directed(rows)
    labels = _scc(out, back)
    successors = {v: set() for v in out if v == labels[v]}
    indegree = dict.fromkeys(successors, 0)
    cyclic = {labels[v] for v in out if v != labels[v]}
    for v, edges in out.items():
        a = labels[v]
        for _, w in edges:
            b = labels[w]
            if v == w:
                cyclic.add(a)
            if a != b and b not in successors[a]:
                successors[a].add(b)
                indegree[b] += 1

    # Kahn rounds on the condensation. Every descendant of a cycle must
    # wait, even if it also has an acyclic incoming path.
    waiting = set(cyclic)
    layers, runnable = [], []
    current = [v for v in successors if not indegree[v]]
    while current:
        layers.append(tuple(current))
        tasks = tuple(v for v in current if v not in waiting)
        if tasks:
            runnable.append(tasks)
        following = []
        for v in current:
            for w in successors[v]:
                if v in waiting:
                    waiting.add(w)
                indegree[w] -= 1
                if not indegree[w]:
                    following.append(w)
        current = sorted(following)

    return DependencyPlan(
        tuple((v, labels[v]) for v in out),
        tuple((v, w) for v in successors for w in sorted(successors[v])),
        tuple(layers),
        tuple(_witness(v, labels, out, back) for v in sorted(cyclic)),
        tuple(v for v in out if v in waiting and v not in cyclic),
        tuple(runnable),
    )


def dependency_plan(connection, *, edge_tag=None, min_weight=None, max_rows=None, closures=None):
    """Plan dependencies of visible tasks using a single parameterized read."""
    return plan_rows(topology_rows(connection, edge_tag, min_weight, max_rows, closures))


if __name__ == "__main__":
    import argparse
    from contextlib import closing
    import json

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
        db.execute("""INSERT INTO graph_vertex VALUES
            (1,'build'),(2,'lint'),(3,'test'),(4,'package'),(5,'ship')""")
        db.execute("""INSERT INTO graph_edge VALUES (10,1,2,'requires',1),
            (11,1,3,'requires',1),(12,3,4,'requires',1),
            (13,4,3,'requires',1),(14,4,5,'requires',1)""")
        plan = dependency_plan(db, edge_tag="requires")
        print(json.dumps(dict(plan._asdict(), order=plan.order)))
