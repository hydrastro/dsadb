"""Single points of failure in the undirected projection of a visible graph."""
from typing import NamedTuple

if __package__:
    from ._graph_input import topology_rows, visible
else:
    from _graph_input import topology_rows, visible


class VertexCut(NamedTuple):
    vertex: int
    sizes: tuple
    separated_pairs: int


class Bridge(NamedTuple):
    edge: int
    sizes: tuple
    separated_pairs: int


class Resilience(NamedTuple):
    labels: tuple
    bridge_blocks: tuple
    vertex_cuts: tuple
    bridges: tuple
    edge_count: int


def resilience_rows(rows):
    """Report bridges and articulation points without rerunning a search per failure."""
    vertices, edges = visible(rows)
    adj = {v: [] for v in vertices}
    edge_count = 0
    for eid, a, b in edges:
        edge_count += 1
        if a != b:
            adj[a].append((eid, b))
            adj[b].append((eid, a))

    entered, low, size, parent = {}, {}, {}, {}
    labels, parts = {}, {}
    cuts, bridges = [], []
    for root in vertices:
        if root in entered:
            continue
        members = []
        splits = []
        stack = [(root, None, iter(adj[root]))]
        entered[root] = low[root] = len(entered)
        size[root] = 1
        while stack:
            v, incoming, neighbors = stack[-1]
            for eid, w in neighbors:
                # A second edge to the parent is a genuine return path.
                if eid == incoming:
                    continue
                if w in entered:
                    low[v] = min(low[v], entered[w])
                    continue
                entered[w] = low[w] = len(entered)
                size[w] = 1
                parent[w] = v
                stack.append((w, eid, iter(adj[w])))
                break
            else:
                stack.pop()
                labels[v] = root
                members.append(v)
                if v == root:
                    continue
                u = parent[v]
                size[u] += size[v]
                low[u] = min(low[u], low[v])
                if low[v] >= entered[u]:
                    parts.setdefault(u, []).append(size[v])
                if low[v] > entered[u]:
                    splits.append((incoming, size[v]))

        total = len(members)
        for eid, left in splits:
            right = total - left
            bridges.append(Bridge(eid, tuple(sorted((left, right))), left * right))
        for v in members:
            if v not in parts:
                continue
            sizes = parts.pop(v)
            remainder = total - 1 - sum(sizes)
            if remainder:
                sizes.append(remainder)
            if len(sizes) > 1:
                separated = ((total-1)**2 - sum(n*n for n in sizes)) // 2
                cuts.append(VertexCut(v, tuple(sorted(sizes)), separated))

    removed = {bridge.edge for bridge in bridges}
    blocks = {}
    for root in vertices:
        if root in blocks:
            continue
        blocks[root] = root
        queue = [root]
        for v in queue:
            for eid, w in adj[v]:
                if eid not in removed and w not in blocks:
                    blocks[w] = root
                    queue.append(w)

    return Resilience(tuple((v, labels[v]) for v in vertices),
                      tuple((v, blocks[v]) for v in vertices),
                      tuple(sorted(cuts)), tuple(sorted(bridges)), edge_count)


def resilience(connection, *, edge_tag=None, min_weight=None, max_rows=None, closures=None):
    """Treat each visible edge as one independent undirected connection."""
    return resilience_rows(topology_rows(connection, edge_tag, min_weight, max_rows, closures))
