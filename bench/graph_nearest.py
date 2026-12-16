"""Compare one native multi-source query with repeated native cost queries."""
import argparse
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import platform
from statistics import median
import tempfile
from time import perf_counter_ns

import dsadb
from bench.graph_api import fixture
from examples.graph_weighted import Nearest, costs_from, minimum_costs, nearest_sources


def expected_rows(ids, step):
    return [Nearest(vertex, ids[i - i % step], i % step, (i % step) // 16 + i % 16)
            for i, vertex in enumerate(ids)]


def shared(db, seeds):
    return [(v, source, cost) for v, source, cost, _ in nearest_sources(db, seeds, backend="native")]


def repeated(db, seeds):
    # Every seed is at a block boundary. The last seed at or before each
    # vertex wins strictly, so this fixture never needs a hop-count tiebreak.
    best = {}
    for seed in seeds:
        for v, cost in costs_from(db, seed, backend="native"):
            if v not in best or cost < best[v][1]:
                best[v] = (seed, cost)
    return [(v, *best[v]) for v in sorted(best)]


def compare(path, ids, count, repeat):
    step = len(ids) // count
    seeds = ids[::step]
    labels = sorted(expected_rows(ids, step))
    expected = [(v, s, c) for v, s, c, _ in labels]
    methods = (shared, repeated)
    samples = {fn: [] for fn in methods}
    result = {"sources": count}
    with ExitStack() as stack:
        readers = {fn: stack.enter_context(dsadb.connect(snapshot=str(path), memory_limit=128 << 20))
                   for fn in methods}
        if nearest_sources(readers[shared], seeds, backend="native") != labels:
            raise RuntimeError("incorrect label or hop count")
        for i in range(repeat + 1):
            # One warm-up, then alternate which reader runs first.
            for fn in methods if i % 2 else methods[::-1]:
                start = perf_counter_ns()
                answer = fn(readers[fn], seeds)
                ms = (perf_counter_ns() - start) / 1e6
                if answer != expected:
                    raise RuntimeError(f"incorrect result from {fn.__name__} with {count} seeds")
                del answer
                if i:
                    samples[fn].append(ms)
        for fn in methods:
            result[fn.__name__] = dict(median_ms=median(samples[fn]), samples_ms=samples[fn],
                                       db_peak_bytes=readers[fn].memory_stats["peak"])
    result["speedup"] = result["repeated"]["median_ms"] / result["shared"]["median_ms"]
    return result


def budgets(path, ids):
    targets = ids * 5
    pairs = [(ids[0], v) for v in targets]
    for fn, args, expected in (
        (minimum_costs, (pairs,), list(range(len(ids))) * 5),
        (nearest_sources, (ids[::64], targets), expected_rows(ids, 64) * 5),
    ):
        for kib in (1024, 1280, 1536, 1792, 2048, 2560, 3072, 4096):
            with dsadb.connect(snapshot=str(path), memory_limit=kib * 1024) as db:
                try:
                    answer = fn(db, *args, backend="native")
                except dsadb.Error as error:
                    if error.status != "LIMIT":
                        raise
                    status = "limit"
                else:
                    if answer != expected:
                        raise RuntimeError(f"wrong result under {kib} KiB")
                    del answer
                    status = "ok"
                peak = db.memory_stats["peak"]
                if db.execute("SELECT 1") != [(1,)]:
                    raise RuntimeError("connection unusable after query")
                yield dict(case=fn.__name__, requests=len(targets), memory_kib=kib,
                           status=status, db_peak_bytes=peak)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--output", type=Path)
    opt = parser.parse_args()
    if not 1 <= opt.repeat <= 10000:
        parser.error("use 1..10000 repeats")
    ids = [(i * 100000007) % 2147483647 - 1073741824 for i in range(4096)]
    with tempfile.TemporaryDirectory() as work:
        path = Path(work) / "scattered.dsix"
        edges = fixture(path, ids, 128 << 20)
        meta = dict(vertices=len(ids), edges=edges, repeat=opt.repeat, memory_mib=128,
                    platform=platform.platform(), python=platform.python_version(),
                    module_sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest())
        rows = []
        for n in (1, 4, 16, 64):
            row = compare(path, ids, n, opt.repeat)
            rows.append(row)
            print(f"{n:2} sources  shared {row['shared']['median_ms']:8.3f} ms  "
                  f"repeated {row['repeated']['median_ms']:8.3f} ms  {row['speedup']:.2f}x", flush=True)
        sweep = list(budgets(path, ids))
        for row in sweep:
            print(f"{row['case']:16} {row['memory_kib']:4} KiB  {row['status']}")
    if opt.output:
        opt.output.write_text(json.dumps(dict(metadata=meta, results=rows, budgets=sweep), indent=2) + "\n")


if __name__ == "__main__":
    main()
