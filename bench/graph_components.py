"""Measure the portable weak-component helper on four known graph families."""
import argparse
from contextlib import closing, contextmanager
import hashlib
import json
from pathlib import Path
import platform
import sqlite3
from statistics import median
import sys
import tempfile
from time import perf_counter_ns
import tracemalloc

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from examples.graph_components import weakly_connected_components
from examples.graph_paths import DDL

SHAPES = ("chain", "star", "clusters", "isolates")


def graph(shape, n, width):
    """Use negative, zero and positive IDs, with a closed-form answer."""
    low = -(n // 2)
    vertices = range(low, low+n)
    if shape == "chain":
        pairs = ((v, v-1) for v in vertices[1:])
    elif shape == "star":
        pairs = ((vertices[-1], v) for v in vertices[:-1])
    elif shape == "clusters":
        # Complete undirected groups stored as one directed edge per pair.
        pairs = ((v, w) for v in vertices for w in range(v - (v-low) % width, v))
    else:
        pairs = iter(())
    edges = [(i, a, b) for i, (a, b) in enumerate(pairs)]
    span = width if shape == "clusters" else 1 if shape == "isolates" else n
    expected = [(v, v - (v-low) % span) for v in vertices]
    return vertices, edges, expected


@contextmanager
def connection(engine, vertices, edges, budget):
    with tempfile.TemporaryDirectory() as work:
        if engine == "sqlite":
            db = sqlite3.connect(":memory:", isolation_level=None)
        else:
            import dsadb
            options = {"live": str(Path(work) / "db")} if engine == "paged" else {}
            db = dsadb.connect(memory_limit=budget, **options)
        with closing(db):
            for statement in DDL:
                db.execute(statement)
            db.execute("BEGIN")
            db.executemany("INSERT INTO graph_vertex VALUES(?,NULL)", ((v,) for v in vertices))
            db.executemany("INSERT INTO graph_edge VALUES(?,?,?,NULL,NULL)", edges)
            db.execute("COMMIT")
            if engine != "paged":
                yield db
                return
            db.vacuum_indexed()
        with closing(dsadb.connect(live=options["live"], reader=True, memory_limit=budget)) as reader:
            yield reader


def measure(db, expected, repeat):
    def verify(labels):
        if labels != expected:
            raise RuntimeError("incorrect component membership or output order")

    verify(weakly_connected_components(db))
    samples = []
    for _ in range(repeat):
        start = perf_counter_ns()
        labels = weakly_connected_components(db)
        samples.append(perf_counter_ns() - start)
        verify(labels)
        del labels
    # Allocation tracing is deliberately outside the timed trials.
    tracemalloc.start()
    try:
        labels = weakly_connected_components(db)
        peak = tracemalloc.get_traced_memory()[1]
        verify(labels)
    finally:
        tracemalloc.stop()
    return dict(median_ms=median(samples)/1e6, samples_ns=samples, python_peak_bytes=peak)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engines", nargs="+", choices=("sqlite", "resident", "paged"),
                        default=["sqlite", "resident", "paged"])
    parser.add_argument("--vertices", type=int, default=4096)
    parser.add_argument("--cluster-size", type=int, default=16)
    parser.add_argument("--repeat", type=int, default=7)
    parser.add_argument("--memory-mib", type=int, default=64)
    args = parser.parse_args()
    if min(args.repeat, args.vertices, args.memory_mib) < 1 or args.cluster_size < 2:
        parser.error("use positive counts and a cluster size of at least two")
    if len(set(args.engines)) != len(args.engines):
        parser.error("choose each engine once")
    meta = dict(options=vars(args), python=platform.python_version(), platform=platform.platform(),
                sqlite=sqlite3.sqlite_version)
    if any(e != "sqlite" for e in args.engines):
        import dsadb
        meta["dsadb_module_sha256"] = hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest()
    results = []
    for shape in SHAPES:
        vertices, edges, expected = graph(shape, args.vertices, args.cluster_size)
        groups = len({v for _, v in expected})
        for engine in args.engines:
            with connection(engine, vertices, edges, args.memory_mib * 1024**2) as db:
                stats = measure(db, expected, args.repeat)
                results.append(dict(engine=engine, shape=shape, vertices=len(vertices),
                                    edges=len(edges), components=groups, **stats))
                print(f"{shape:9} {engine:9} {len(edges):7} edges  {groups:5} components  "
                      f"{stats['median_ms']:8.3f} ms", file=sys.stderr)
    print(json.dumps(dict(metadata=meta, results=results), indent=2))


if __name__ == "__main__":
    main()
