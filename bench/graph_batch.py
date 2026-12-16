"""Compare one batch to individual native path requests on the same connection."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import statistics
import tempfile
import time

import dsadb
from graph_traversal import QUERY, populate


def expected(start, end):
    if start > end:
        return None
    return (start,) + tuple(item for v in range(start, end) for item in (v, v+1))


def measure(db, n, size, repeat):
    samples, medians = [], {}
    for sources in (1, 4):
        pairs = []
        for i in range(size):
            start = 2 + i % sources * (n // 5)
            delta = 1 + (37 * i) % min(256, n - start)
            target = {1: start, 2: start - 1}.get(i % 16, start + delta)
            pairs.append((start, target))
        pairs[-1] = pairs[0]
        want = [expected(a, b) for a, b in pairs]
        methods = {
            "single": lambda: [db.graph_shortest_path(QUERY, a, b) for a, b in pairs],
            "batch": lambda: db.graph_shortest_paths(QUERY, pairs),
        }
        for r in range(repeat + 1):
            for name in (reversed(methods) if r % 2 else methods):
                begin = time.perf_counter_ns()
                result = methods[name]()
                elapsed = (time.perf_counter_ns() - begin) / 1e6
                if result != want:
                    raise RuntimeError(f"wrong path from {name} with {sources} sources")
                del result
                if r:
                    samples.append(dict(round=r, sources=sources, method=name, elapsed_ms=elapsed))
        medians[sources] = {k: statistics.median(s["elapsed_ms"] for s in samples
                            if s["sources"] == sources and s["method"] == k) for k in methods}
    return dict(medians_ms=medians, samples=samples, connection_memory=db.memory_stats)


def measure_distances(db, n, size, repeat):
    # Many origins, one destination. The shortest route from i to n
    # follows every link. A reversed distance search needs just one BFS.
    pairs = [(1 + i * (n - 1) // size, n) for i in range(size)]
    want = [n - a for a, _ in pairs]
    methods = {"paths": db.graph_shortest_paths, "distances": db.graph_distances}
    samples = []
    for r in range(repeat + 1):
        for name in (reversed(methods) if r % 2 else methods):
            begin = time.perf_counter_ns()
            result = methods[name](QUERY, pairs)
            elapsed = (time.perf_counter_ns() - begin) / 1e6
            if name == "paths":
                if len(result) != size or any(row != expected(a, b) for row, (a, b) in zip(result, pairs)):
                    raise RuntimeError("wrong route in distance reference")
            elif result != want:
                raise RuntimeError("wrong hop count")
            del result
            if r:
                samples.append(dict(round=r, method=name, elapsed_ms=elapsed))
    medians = {k: statistics.median(s["elapsed_ms"] for s in samples if s["method"] == k)
               for k in methods}
    return dict(medians_ms=medians, samples=samples, returned_path_ids=sum(want)*2+size,
                connection_memory=db.memory_stats)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vertices", type=int, default=10000)
    parser.add_argument("--pairs", type=int, default=32)
    parser.add_argument("--repeat", type=int, default=7)
    parser.add_argument("--memory-mib", type=int, default=256)
    parser.add_argument("--distances", action="store_true", help="compare paths and hop counts to one target")
    args = parser.parse_args()
    run = measure_distances if args.distances else measure
    n = args.vertices
    if not (10 <= n <= 1000000000 and args.repeat > 0 and args.memory_mib > 0 and args.pairs >= 8):
        parser.error("require 10 to 1000000000 vertices, positive repeat and memory, at least 8 pairs")
    memory = args.memory_mib << 20
    report = dict(distances=args.distances, vertices=n, edges=n - 1 + (n - 1) // 7 + 2, pairs=args.pairs, repeat=args.repeat,
                  dsadb=os.getenv("DSADB_REVISION"), dsa=os.getenv("DSADB_DSA_REVISION"),
                  module_sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest())
    with tempfile.TemporaryDirectory() as root:
        snap = str(Path(root) / "graph.dsix")
        with dsadb.connect(memory_limit=memory) as db:
            populate(db, n)
            db.save_indexed(snap)
            report["resident"] = run(db, n, args.pairs, args.repeat)
        with dsadb.connect(snapshot=snap, memory_limit=memory) as db:
            report["paged"] = run(db, n, args.pairs, args.repeat)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
