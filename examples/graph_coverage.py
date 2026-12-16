"""Assign a batch of targets to their closest sources and report uncovered requests."""
import argparse
from contextlib import ExitStack, closing
from itertools import tee
import json
import sys

if __package__:
    from .graph_paths import DDL
    from .graph_closures import Closures
    from .graph_impact import graph_impact
    from .graph_weighted import nearest_sources, nearest_two_sources
else:
    from graph_paths import DDL
    from graph_closures import Closures
    from graph_impact import graph_impact
    from graph_weighted import nearest_sources, nearest_two_sources


DEFAULT_LIMIT = 100000


def graph_coverage(connection, sources, targets, *, direction="out", edge_tag=None,
                   min_weight=None, max_cost=None, max_rows=DEFAULT_LIMIT,
                   max_sources=DEFAULT_LIMIT, max_targets=DEFAULT_LIMIT,
                   details=False, backend="auto", backup=False, closures=None):
    """Count requests and optionally model one unavailable source at a time."""
    if any(type(n) is not int or n < 1 for n in (max_rows, max_sources, max_targets)):
        raise ValueError("coverage requires positive row, source and target limits")
    if type(backup) is not bool:
        raise ValueError("backup must be a boolean")
    # Keep one copy of each requested ID for unassigned answers. The helper
    # consumes at most max_targets + 1 values from a one-shot iterator.
    batch, requests = tee(targets)
    query = nearest_two_sources if backup else nearest_sources
    answers = query(connection, sources, batch, direction=direction,
                    edge_tag=edge_tag, min_weight=min_weight, max_cost=max_cost,
                    max_rows=max_rows, max_sources=max_sources, max_targets=max_targets,
                    backend=backend, closures=closures)
    groups, missing = {}, []
    transfers, exposed = {}, []
    primary_rows, backup_rows = [], []
    for answer, vertex in zip(answers, requests):
        row = answer.primary if backup and answer else answer
        other = answer.backup if backup and answer else None
        if details:
            primary_rows.append(row._asdict() if row is not None else None)
            if backup:
                backup_rows.append(other._asdict() if other is not None else None)
        if row is None:
            missing.append(vertex)
            continue
        if row.source not in groups:
            groups[row.source] = dict(source=row.source, assigned=0, total_cost=0, highest_cost=0)
            if backup:
                groups[row.source].update(reassigned=0, lost=0, extra_cost=0)
        group = groups[row.source]
        group["assigned"] += 1
        group["total_cost"] += row.cost
        group["highest_cost"] = max(group["highest_cost"], row.cost)
        if backup:
            if other is None:
                exposed.append(vertex)
                group["lost"] += 1
                continue
            extra = other.cost - row.cost
            group["reassigned"] += 1
            group["extra_cost"] += extra
            key = row.source, other.source
            if key not in transfers:
                transfers[key] = dict(source=row.source, backup=other.source, requests=0, extra_cost=0)
            transfers[key]["requests"] += 1
            transfers[key]["extra_cost"] += extra
    result = dict(schema_version=1, direction=direction, max_cost=max_cost, requested=len(answers),
                  assigned=len(answers) - len(missing), unassigned_targets=missing,
                  by_source=[groups[key] for key in sorted(groups)])
    if closures:
        result.update(vertex_ids_requested=len(closures.vertices), edge_ids_requested=len(closures.edges))
    if backup:
        result.update(protected=result["assigned"] - len(exposed), without_backup_targets=exposed,
                      transfers=[transfers[key] for key in sorted(transfers)])
    if details:
        result["assignments"] = primary_rows
        if backup:
            result["backups"] = backup_rows
    return result


def demo():
    import sqlite3
    db = sqlite3.connect(":memory:")
    for sql in DDL:
        db.execute(sql)
    db.execute("""INSERT INTO graph_vertex VALUES
        (10,'west depot'), (20,'east depot'), (30,'customer'), (40,'island')""")
    db.execute("""INSERT INTO graph_edge VALUES
        (101,10,30,'road',7), (102,20,30,'road',3), (103,30,10,'road',2)""")
    return db


def demo_network(db):
    """Six depots, shared junctions and a few customers beyond the road network."""
    for sql in DDL:
        db.execute(sql)
    depots = [101, 202, 303, 404, 505, 606]
    vertices = [(v, "depot") for v in depots]
    edges, targets = [], []

    def road(a, b, cost):
        edges.append((len(edges)+1, a, b, "road", cost))

    for i, (size, exclusive) in enumerate(((18, 2), (15, 5), (12, 0), (11, 3), (10, 1), (8, 0))):
        hub = 5000 + 4*i
        for lane in range(4):
            vertices.append((hub+lane, "junction"))
            road(depots[i], hub+lane, 2)
            if lane:
                road(depots[(i+lane) % len(depots)], hub+lane, 3 + (3*i+lane) % 8)
        for j in range(size):
            target = 10000 + len(targets)
            targets.append(target)
            vertices.append((target, "customer"))
            road(hub + (0 if j < exclusive else 1 + j % 3), target, 1 + j % 5)
    for target in (20001, 20002, 20003):
        targets.append(target)
        vertices.append((target, "island"))
    db.executemany("INSERT INTO graph_vertex VALUES(?,?)", vertices)
    db.executemany("INSERT INTO graph_edge VALUES(?,?,?,?,?)", edges)
    return depots, targets


def target_ids(stream):
    line = 0
    while True:
        raw = stream.readline(65)
        if not raw:
            return
        line += 1
        if len(raw) > 64:
            raise ValueError(f"target line {line} exceeds 64 characters")
        raw = raw.strip()
        if raw:
            try:
                value = int(raw, 10)
            except ValueError:
                raise ValueError(f"invalid target on line {line}") from None
            yield value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    db = parser.add_mutually_exclusive_group(required=True)
    db.add_argument("--demo", action="store_true", help="use a disposable SQLite example")
    db.add_argument("--demo-network", action="store_true", help="use a six-depot example")
    db.add_argument("--snapshot", help="read a trusted DSADB indexed snapshot as its local owner")
    parser.add_argument("--source", type=int, action="append", help="repeat for multiple sources")
    ids = parser.add_mutually_exclusive_group()
    ids.add_argument("--target", type=int, action="append", help="repeat for multiple targets")
    ids.add_argument("--target-file", help="one target ID per line, or - for standard input")
    parser.add_argument("--direction", choices=("out", "in", "either"), default="out")
    parser.add_argument("--edge-tag")
    parser.add_argument("--min-weight", type=int)
    parser.add_argument("--close-vertex", type=int, action="append", default=[],
                        help="exclude this vertex and every incident edge, repeatable")
    parser.add_argument("--close-edge", type=int, action="append", default=[],
                        help="exclude this edge in both traversal directions, repeatable")
    parser.add_argument("--max-closures", type=int, default=DEFAULT_LIMIT,
                        help="bound combined vertex and edge inputs including duplicates")
    parser.add_argument("--compare", action="store_true", help="compare assignments before and after closures")
    parser.add_argument("--routes", action="store_true", help="compare exact paths and include IDs in JSON")
    parser.add_argument("--max-output-ids", type=int, default=DEFAULT_LIMIT,
                        help="bound path output across both scenarios with --routes")
    parser.add_argument("--max-cost", type=int)
    parser.add_argument("--max-rows", type=int, default=DEFAULT_LIMIT)
    parser.add_argument("--max-sources", type=int, default=DEFAULT_LIMIT)
    parser.add_argument("--max-targets", type=int, default=DEFAULT_LIMIT)
    parser.add_argument("--memory-mib", type=int, default=64)
    parser.add_argument("--backend", choices=("auto", "native", "python"), default="auto")
    output_format = parser.add_mutually_exclusive_group()
    output_format.add_argument("--details", action="store_true", help="include assignments in request order")
    output_format.add_argument("--html", action="store_true",
                               help="print an aggregate report as standalone HTML")
    parser.add_argument("--require-all", action="store_true", help="exit 3 if any request is unassigned")
    parser.add_argument("--backup", action="store_true", help="include the next distinct source when available")
    parser.add_argument("--require-backup", action="store_true",
                        help="include backups and exit 3 unless every request has two sources")
    args = parser.parse_args()
    compare = args.compare or args.routes
    if args.snapshot is not None and (not args.source or not (args.target or args.target_file)):
        parser.error("a snapshot needs --source and either --target or --target-file")
    if not 1 <= args.memory_mib <= 4095:
        parser.error("--memory-mib must be in 1..4095")
    errors = (ImportError, OSError, ValueError, OverflowError, RuntimeError, MemoryError)
    try:
        closed = Closures(vertices=args.close_vertex, edges=args.close_edge, max_ids=args.max_closures)
        with ExitStack() as stack:
            if args.demo:
                conn = demo()
            elif args.demo_network and args.backend != "native":
                import sqlite3
                conn = sqlite3.connect(":memory:")
            else:
                import dsadb
                errors += (dsadb.Error,)
                conn = dsadb.connect(snapshot=args.snapshot, memory_limit=args.memory_mib << 20)
            stack.enter_context(closing(conn))
            sources, targets = demo_network(conn) if args.demo_network else ([10, 20], [30, 40])
            targets = args.target or targets
            if args.target_file:
                stream = (sys.stdin if args.target_file == "-" else
                          stack.enter_context(open(args.target_file, encoding="utf-8")))
                targets = target_ids(stream)
            options = dict(direction=args.direction, edge_tag=args.edge_tag, min_weight=args.min_weight,
                           max_cost=args.max_cost, max_rows=args.max_rows, max_sources=args.max_sources,
                           max_targets=args.max_targets, backend=args.backend)
            if compare:
                report = graph_impact(conn, args.source or sources, targets, closures=closed,
                                      routes=args.routes, details=args.details or (args.routes and not args.html),
                                      backup=args.backup or args.require_backup, max_output_ids=args.max_output_ids,
                                      **options)
            else:
                report = graph_coverage(conn, args.source or sources, targets, closures=closed or None,
                                        details=args.details, backup=args.backup or args.require_backup or args.html,
                                        **options)
            if not report["requested"]:
                raise ValueError("provide at least one target ID")
            if args.html and compare:
                if __package__:
                    from .graph_impact_report import render_impact
                else:
                    from graph_impact_report import render_impact
                output = render_impact(report, demo=args.demo or args.demo_network)
            elif args.html:
                if __package__:
                    from .graph_coverage_report import render_coverage
                else:
                    from graph_coverage_report import render_coverage
                output = render_coverage(report, demo=args.demo or args.demo_network)
            else:
                output = json.dumps(report, indent=2)
    except errors as exc:
        print("graph coverage failed:", str(exc) or type(exc).__name__, file=sys.stderr)
        return 1
    print(output)
    if compare:
        if args.require_backup and report["protected_after"] != report["requested"]:
            return 3
        return 3 if args.require_all and report["assigned_after"] < report["requested"] else 0
    if args.require_backup and report["protected"] != report["requested"]:
        return 3
    return 3 if args.require_all and report["unassigned_targets"] else 0


if __name__ == "__main__":
    sys.exit(main())
