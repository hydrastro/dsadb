"""Rank independent single-road and vertex closures using one bounded graph read."""
import argparse
from collections import Counter
from contextlib import ExitStack, closing
import json
import sys

if __package__:
    from ._graph_input import graph_projection, native_method
    from .graph_closures import Closures
    from .graph_coverage import demo_network, target_ids
    from .graph_weighted import _ids, _orient, _read, _two_search, _validate
else:
    from _graph_input import graph_projection, native_method
    from graph_closures import Closures
    from graph_coverage import demo_network, target_ids
    from graph_weighted import _ids, _orient, _read, _two_search, _validate


class _Without:
    """A search only reads outgoing arcs. Suppress one candidate without copying the graph."""
    def __init__(self, graph, vertex, edge):
        self.graph = graph
        self.vertex = vertex
        self.edge = edge

    def __getitem__(self, node):
        # A closed vertex is never a root, and cannot be reached by an incoming arc.
        return (arc for arc in self.graph[node] if arc[0] != self.edge and arc[1] != self.vertex)


def _assignments(graph, roots, goals, max_cost):
    ranked = _two_search(graph, roots, goals, max_cost)
    choices = {}
    for goal in goals:
        if goal in ranked:
            sources = ranked[goal]
            primary = next(iter(sources))
            choices[goal] = (primary, sources[primary][0], len(sources) == 2)
    return choices


def _impact(kind, ident, requests, before, after):
    lost = exposed = lost_both = moved = higher = extra = 0
    for v, (source, cost, protected) in before.items():
        n = requests[v]
        if v not in after:
            lost += n
            if protected:
                lost_both += n
            continue
        new_source, new_cost, still_protected = after[v]
        if protected and not still_protected:
            exposed += n
        if new_source != source:
            moved += n
        if new_cost > cost:
            higher += n
            extra += n * (new_cost - cost)
    return dict(kind=kind, id=ident, lost=lost, newly_exposed=exposed, lost_both=lost_both,
                changed_source=moved, higher_cost=higher, extra_cost=extra)


def rank_closures(connection, sources, targets, *, candidates=None, direction="out", max_cost=None,
                  edge_tag=None, min_weight=None, max_rows=100000, max_sources=100000, max_targets=100000,
                  max_candidates=256, max_work=5000000, backend="auto"):
    """Treat every candidate separately. Omit candidates to rank all usable visible edge IDs."""
    _validate(direction, max_cost)
    for name, value in (("max_rows", max_rows), ("max_sources", max_sources), ("max_targets", max_targets),
                        ("max_candidates", max_candidates), ("max_work", max_work)):
        if type(value) is not int or value < 1:
            raise ValueError(f"{name} must be a positive integer")
    if candidates is not None:
        if not isinstance(candidates, Closures):
            raise ValueError("candidates must be a Closures object")
        if len(candidates.vertices) + len(candidates.edges) > max_candidates:
            raise ValueError("too many candidates for max_candidates")
    native = native_method(connection, "graph_closure_impacts", backend)
    seeds = _ids(sources, max_sources, "max_sources")
    goals = _ids(targets, max_targets, "max_targets")
    if not seeds or not goals:
        raise ValueError("provide sources and targets")
    if native is not None:
        sql, params = graph_projection(edge_tag, min_weight, max_rows, weighted=True)
        ids = None if candidates is None else (candidates.vertices, candidates.edges)
        # Bounds above SIZE_MAX cannot constrain a native allocation.
        assigned, protected, work, impacts = native(
            sql, seeds, goals, params=params, direction=direction, max_cost=max_cost, max_rows=max_rows,
            max_sources=max_sources, max_targets=max_targets, candidates=ids,
            max_candidates=min(max_candidates, 2 * sys.maxsize + 1), max_work=min(max_work, 2 * sys.maxsize + 1))
        fields = ("kind", "id", "lost", "newly_exposed", "lost_both", "changed_source", "higher_cost", "extra_cost")
        rows = [dict(zip(fields, impact)) for impact in impacts]
    else:
        assigned, protected, work, rows = _portable(
            _read(connection, edge_tag, min_weight, max_rows), seeds, Counter(goals), candidates,
            direction, max_cost, max_candidates, max_work)
    rows.sort(key=lambda r: (-r["lost"], -r["newly_exposed"], -r["extra_cost"],
                             -r["changed_source"], r["kind"], r["id"]))
    return dict(schema_version=1, direction=direction, max_cost=max_cost, requested=len(goals),
                assigned_before=assigned, protected_before=protected, work=work, ranking=rows)


def _portable(raw, seeds, requests, candidates, direction, max_cost, max_candidates, max_work):
    if candidates is None:
        # Enumerate before orienting. In either direction an edge can occur twice.
        edges = []
        for outgoing in raw.values():
            for eid, _, _ in outgoing:
                if len(edges) == max_candidates:
                    raise ValueError("too many visible roads for max_candidates")
                edges.append(eid)
        candidates = Closures(edges=edges, max_ids=max_candidates)
    graph = _orient(raw, direction, False)
    del raw
    scenarios = [("vertex", v) for v in candidates.vertices] + [("edge", e) for e in candidates.edges]
    requested = sum(requests.values())
    work = (1 + len(scenarios)) * (len(graph) + sum(map(len, graph.values())) + len(seeds) + requested)
    if work > max_work:
        raise ValueError("closure ranking exceeds max_work")
    roots = set(seeds).intersection(graph)
    goals = set(requests).intersection(graph)
    before = _assignments(graph, roots, goals, max_cost)
    assigned = sum(requests[v] for v in before)
    protected = sum(requests[v] for v in before if before[v][2])
    rows = []
    # Deletion cannot bring an unreachable target into service.
    goals = set(before)
    for kind, ident in scenarios:
        vertex = ident if kind == "vertex" else None
        edge = ident if kind == "edge" else None
        active = _Without(graph, vertex, edge)
        after = _assignments(active, roots - {vertex}, goals - {vertex}, max_cost)
        rows.append(_impact(kind, ident, requests, before, after))
    return assigned, protected, work, rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--demo-network", action="store_true", help="use the six-depot example")
    source.add_argument("--snapshot", help="read a trusted DSADB snapshot as its local owner")
    parser.add_argument("--backend", choices=("auto", "native", "python"), default="auto")
    parser.add_argument("--source", type=int, action="append")
    batch = parser.add_mutually_exclusive_group()
    batch.add_argument("--target", type=int, action="append")
    batch.add_argument("--target-file", help="one target ID per line, or - for standard input")
    parser.add_argument("--vertex", type=int, action="append", default=[], help="one independent candidate")
    parser.add_argument("--edge", type=int, action="append", default=[], help="omit both kinds for all usable edges")
    parser.add_argument("--direction", choices=("out", "in", "either"), default="out")
    parser.add_argument("--edge-tag")
    parser.add_argument("--min-weight", type=int)
    parser.add_argument("--max-cost", type=int)
    parser.add_argument("--max-rows", type=int, default=100000)
    parser.add_argument("--max-sources", type=int, default=100000)
    parser.add_argument("--max-targets", type=int, default=100000)
    parser.add_argument("--max-candidates", type=int, default=256)
    parser.add_argument("--max-work", type=int, default=5000000)
    parser.add_argument("--memory-mib", type=int, default=64)
    parser.add_argument("--require-no-loss", action="store_true", help="exit 3 if any candidate causes service loss")
    parser.add_argument("--preserve-backups", action="store_true",
                        help="exit 3 if any request with two sources loses one or both")
    parser.add_argument("--html", action="store_true", help="print a standalone ranking report")
    args = parser.parse_args()
    if args.snapshot is not None and not (args.source and (args.target or args.target_file)):
        parser.error("a snapshot needs --source and either --target or --target-file")
    if not 1 <= args.memory_mib <= 4095:
        parser.error("--memory-mib must be in 1..4095")
    errors = (ImportError, OSError, ValueError, OverflowError, MemoryError, RuntimeError)
    try:
        candidates = None
        if args.vertex or args.edge:
            candidates = Closures(vertices=args.vertex, edges=args.edge, max_ids=args.max_candidates)
        if args.demo_network and args.backend != "native":
            import sqlite3
            db = sqlite3.connect(":memory:")
        else:
            import dsadb
            errors += (dsadb.Error,)
            db = dsadb.connect(snapshot=args.snapshot, memory_limit=args.memory_mib << 20)
        with closing(db), ExitStack() as stack:
            seeds, targets = demo_network(db) if args.demo_network else (args.source, args.target)
            targets = args.target or targets
            if args.target_file:
                stream = (sys.stdin if args.target_file == "-" else
                          stack.enter_context(open(args.target_file, encoding="utf-8")))
                targets = target_ids(stream)
            report = rank_closures(db, args.source or seeds, targets, candidates=candidates,
                                   direction=args.direction, edge_tag=args.edge_tag, min_weight=args.min_weight,
                                   max_cost=args.max_cost, max_rows=args.max_rows, max_sources=args.max_sources,
                                   max_targets=args.max_targets, max_candidates=args.max_candidates,
                                   max_work=args.max_work, backend=args.backend)
        if args.html:
            if __package__:
                from .graph_risk_report import render_risk
            else:
                from graph_risk_report import render_risk
            output = render_risk(report, demo=args.demo_network)
        else:
            output = json.dumps(report, indent=2)
    except errors as exc:
        print("graph ranking failed:", str(exc) or type(exc).__name__, file=sys.stderr)
        return 1
    print(output)
    for row in report["ranking"]:
        if args.require_no_loss and row["lost"]:
            return 3
        if args.preserve_backups and (row["newly_exposed"] or row["lost_both"]):
            return 3
    return 0


if __name__ == "__main__":
    sys.exit(main())
