"""Audit directed dependencies and undirected resilience using one bounded SQL read."""
import argparse
from collections import Counter
from contextlib import closing
import json
import sys

if __package__:
    from .graph_dependencies import plan_rows
    from .graph_paths import DDL
    from ._graph_input import filtered_topology, graph_rows, topology_rows
    from .graph_closures import Closures
    from .graph_resilience import resilience_rows
else:
    from graph_dependencies import plan_rows
    from graph_paths import DDL
    from _graph_input import filtered_topology, graph_rows, topology_rows
    from graph_closures import Closures
    from graph_resilience import resilience_rows


DEFAULT_LIMIT = 100000


def graph_audit(connection, *, edge_tag=None, min_weight=None, max_rows=DEFAULT_LIMIT,
                details=False, closures=None):
    """Return a JSON-ready report. Refuse an incomplete graph instead of truncating."""
    if max_rows is None:
        raise ValueError("audit requires a finite max_rows")
    rows = topology_rows(connection, edge_tag, min_weight, max_rows, closures)
    return _summary(plan_rows(rows), resilience_rows(rows), details)


def _summary(plan, resilience, details):
    cyclic = {path[0] for path in plan.cycles}
    report = {
        "schema_version": 1,
        "vertices": len(plan.labels),
        "edges": resilience.edge_count,
        "weak_components": sum(v == label for v, label in resilience.labels),
        "strong_components": sum(v == label for v, label in plan.labels),
        "acyclic": not plan.cycles,
        "cyclic_vertices": sum(label in cyclic for _, label in plan.labels),
        "cycles": plan.cycles,
        "blocked": plan.blocked,
        "runnable": sum(map(len, plan.runnable_layers)),
        "bridges": [b._asdict() for b in sorted(resilience.bridges,
                    key=lambda b: (-b.separated_pairs, b.edge))],
        "vertex_cuts": [c._asdict() for c in sorted(resilience.vertex_cuts,
                        key=lambda c: (-c.separated_pairs, c.vertex))],
    }
    if details:
        report.update(weak_labels=resilience.labels, strong_labels=plan.labels,
                      bridge_blocks=resilience.bridge_blocks, arcs=plan.arcs,
                      component_layers=plan.component_layers, runnable_layers=plan.runnable_layers)
    return report


def _separated(before, after):
    # Deletion can only split components. Restrict both partitions to
    # surviving IDs before subtracting counts of unordered pairs. An old
    # component's canonical ID may itself have been removed.
    prior = dict(before)
    original = Counter(prior[v] for v, _ in after)
    remaining = Counter(label for _, label in after)

    def pairs(groups):
        return sum(n*(n-1)//2 for n in groups.values())

    return pairs(original) - pairs(remaining)


def compare_audits(connection, *, closures, edge_tag=None, min_weight=None,
                   max_rows=DEFAULT_LIMIT, details=False):
    """Two audits from one projection, plus losses among surviving vertices."""
    if not isinstance(closures, Closures):
        raise ValueError("comparison needs a Closures object")
    if max_rows is None:
        raise ValueError("audit requires a finite max_rows")
    rows = graph_rows(connection, edge_tag, min_weight, max_rows)
    plan, network = plan_rows(rows), resilience_rows(rows)
    active = filtered_topology(rows, closures)
    new_plan, new_network = plan_rows(active), resilience_rows(active)
    runnable = {v for layer in plan.runnable_layers for v in layer}
    newly_runnable = sorted(v for layer in new_plan.runnable_layers for v in layer if v not in runnable)
    changes = dict(
        surviving_vertices=len(new_plan.labels),
        weak_separated_pairs=_separated(network.labels, new_network.labels),
        strong_separated_pairs=_separated(plan.labels, new_plan.labels),
        new_bridges=sorted({b.edge for b in new_network.bridges} - {b.edge for b in network.bridges}),
        new_vertex_cuts=sorted({c.vertex for c in new_network.vertex_cuts} - {c.vertex for c in network.vertex_cuts}),
        newly_runnable=newly_runnable,
    )
    return dict(schema_version=1, before=_summary(plan, network, details),
                after=_summary(new_plan, new_network, details), changes=changes)


def _demo():
    import sqlite3
    db = sqlite3.connect(":memory:")
    for sql in DDL:
        db.execute(sql)
    db.execute("INSERT INTO graph_vertex VALUES(1,'build'),(2,'lint'),(3,'test'),(4,'package'),(5,'ship')")
    db.execute("""INSERT INTO graph_edge VALUES (10,1,2,'requires',1),
        (11,1,3,'requires',1),(12,3,4,'requires',1),
        (13,4,3,'requires',1),(14,4,5,'requires',1)""")
    return db


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--demo", action="store_true", help="use a disposable SQLite example")
    source.add_argument("--snapshot", help="read a trusted DSADB indexed snapshot as its local owner")
    parser.add_argument("--close-vertex", type=int, action="append", default=[])
    parser.add_argument("--close-edge", type=int, action="append", default=[])
    parser.add_argument("--max-closures", type=int, default=DEFAULT_LIMIT)
    parser.add_argument("--compare", action="store_true", help="compare both topologies from one SQL read")
    parser.add_argument("--edge-tag")
    parser.add_argument("--min-weight", type=int)
    parser.add_argument("--max-rows", type=int, default=DEFAULT_LIMIT,
                        help="fail if projected vertices plus edges exceed this limit")
    parser.add_argument("--memory-mib", type=int, default=64, help="DSADB engine budget only")
    parser.add_argument("--details", action="store_true", help="include labels, arcs and processing rounds")
    parser.add_argument("--require-dag", action="store_true", help="exit 3 after reporting any cycle")
    args = parser.parse_args()
    if args.memory_mib < 1:
        parser.error("--memory-mib must be positive")
    errors = (ImportError, OSError, ValueError, OverflowError, MemoryError)
    try:
        closed = Closures(vertices=args.close_vertex, edges=args.close_edge, max_ids=args.max_closures)
        if args.demo:
            db = _demo()
        else:
            import dsadb
            errors += (dsadb.Error,)
            db = dsadb.connect(snapshot=args.snapshot, memory_limit=args.memory_mib * 1024**2)
        with closing(db):
            query = compare_audits if args.compare else graph_audit
            report = query(db, edge_tag=args.edge_tag, min_weight=args.min_weight, closures=closed,
                           max_rows=args.max_rows, details=args.details)
        output = json.dumps(report, indent=2)
    except errors as exc:
        print("graph audit failed:", str(exc) or type(exc).__name__, file=sys.stderr)
        return 1
    print(output)
    final = report["after"] if args.compare else report
    return 3 if args.require_dag and not final["acyclic"] else 0


if __name__ == "__main__":
    sys.exit(main())
