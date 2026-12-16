"""Measure one graph projection and native BFS including Python result creation."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import statistics
import tempfile
import time

import dsadb

QUERY = ("SELECT 0 AS kind,id,0 AS src,0 AS dst FROM v UNION ALL "
         "SELECT 1,id,src,dst FROM e")


def populate(db, n):
    db.execute("CREATE TABLE v(id INT PRIMARY KEY)")
    db.execute("CREATE TABLE e(id INT PRIMARY KEY,src INT NOT NULL,dst INT NOT NULL)")
    db.execute(f"INSERT INTO v SELECT value FROM generate_series(1,{n})")
    chain = f" FROM generate_series(1,{n - 1})"
    db.execute(f"INSERT INTO e SELECT value+{n},value,value+1" + chain + " WHERE value%7=0")
    db.execute("INSERT INTO e SELECT value,value,value+1" + chain)
    # A loop and a dangling shortcut. Neither can shorten the route.
    db.execute(f"INSERT INTO e VALUES(-1,1,1),(-2,1,{n+1})")


def measure(db, n, repeat):
    forward = (1,) + tuple(item for i in range(1, n) for item in (i, i + 1))
    cases = [("forward", 1, n, "out", None, forward),
             ("reverse", n, 1, "in", None, forward[::-1]),
             ("bounded_miss", 1, n, "either", 3, None)]
    samples = []
    for r in range(repeat + 1):
        for label, src, dst, direction, limit, expected in (reversed(cases) if r % 2 else cases):
            begin = time.perf_counter_ns()
            path = db.graph_shortest_path(QUERY, src, dst, direction, limit)
            elapsed = (time.perf_counter_ns() - begin) / 1e6
            if path != expected:
                raise RuntimeError(f"wrong shortest path in {label}")
            if r:
                samples.append(dict(round=r, case=label, elapsed_ms=elapsed))
    medians = {c[0]: statistics.median(s["elapsed_ms"] for s in samples if s["case"] == c[0]) for c in cases}
    return dict(medians_ms=medians, samples=samples, connection_memory=db.memory_stats)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vertices", type=int, default=10000)
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--memory-mib", type=int, default=256)
    args = parser.parse_args()
    n = args.vertices
    if not (5 <= n <= 1000000000 and args.repeat > 0 and args.memory_mib > 0):
        parser.error("require 5 to 1000000000 vertices, positive repeat and memory")
    memory = args.memory_mib << 20
    report = dict(vertices=n, edges=n - 1 + (n - 1) // 7 + 2, repeat=args.repeat,
                  dsadb=os.getenv("DSADB_REVISION"), dsa=os.getenv("DSADB_DSA_REVISION"),
                  module_sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest())
    with tempfile.TemporaryDirectory() as root:
        snap = str(Path(root) / "graph.dsix")
        with dsadb.connect(memory_limit=memory) as db:
            populate(db, n)
            db.save_indexed(snap)
            report["resident"] = measure(db, n, args.repeat)
        with dsadb.connect(snapshot=snap, memory_limit=memory) as db:
            report["paged"] = measure(db, n, args.repeat)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
