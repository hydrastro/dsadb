"""One two-source search versus recomputing after each primary source outage."""
import argparse
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import platform
from statistics import median
import tempfile
from time import perf_counter_ns
import tracemalloc

import dsadb
from bench.graph_api import fixture
from examples.graph_weighted import (Nearest, NearestPair, RoutePair, nearest_sources,
                                     nearest_paths, nearest_two_sources, nearest_two_paths)


def recompute(db, sources, targets, direction, paths):
    """Call the original native helper once, then only for each failed source's affected targets."""
    query = nearest_paths if paths else nearest_sources
    pair = RoutePair if paths else NearestPair
    primary = query(db, sources, targets, direction=direction, backend="native")
    groups = {}
    for i, row in enumerate(primary):
        if row is not None:
            owner = row.ids[0] if paths else row.source
            groups.setdefault(owner, []).append(i)
    result = [None] * len(primary)
    for owner, indices in groups.items():
        remaining = [s for s in sources if s != owner]
        backups = query(db, remaining, [targets[i] for i in indices], direction=direction, backend="native")
        for i, other in zip(indices, backups):
            result[i] = pair(primary[i], other)
    return result


def known(ids, step, indices, direction):
    # Sources at 16-vertex block boundaries. Every step forward costs
    # one per index. In either direction, reverse shortcuts cost the same.
    expected = []
    for i in indices:
        choices = []
        for j in range(0, len(ids), step):
            if direction == "out" and j > i:
                break
            gap = abs(i - j)
            choices.append((gap, gap//16 + gap % 16, ids[j]))
        rows = [Nearest(ids[i], s, c, h) for c, h, s in sorted(choices)[:2]]
        expected.append(NearestPair(rows[0], rows[1] if len(rows) > 1 else None))
    return expected


def measure(path, ids, count, direction, paths, repeat):
    step = len(ids) // count
    seeds = ids[::step]
    indices = list(range(0, len(ids), step)) if paths else list(range(len(ids)))
    if paths:
        indices = [i + step//4 for i in indices]
    goals = [ids[i] for i in indices]
    check = known(ids, step, indices, direction)
    query = nearest_two_paths if paths else nearest_two_sources
    keys = ("native", "python", "recompute")
    times = {key: [] for key in keys}
    row = dict(sources=count, direction=direction, paths=paths, targets=len(goals),
               protected=sum(r.backup is not None for r in check),
               repeated_reads=1+len({r.primary.source for r in check}))
    with ExitStack() as stack:
        readers = {key: stack.enter_context(dsadb.connect(snapshot=str(path), memory_limit=128 << 20))
                   for key in keys}

        def run(key):
            if key == "recompute":
                return recompute(readers[key], seeds, goals, direction, paths)
            return query(readers[key], seeds, goals, direction=direction, backend=key)

        reference = run("recompute")
        if paths:
            def label(route):
                return Nearest(route.ids[-1], route.ids[0], route.cost, len(route.ids)//2) if route else None
            observed = [NearestPair(label(r.primary), label(r.backup)) for r in reference]
        else:
            observed = reference
        if observed != check or run("native") != reference or run("python") != reference:
            raise RuntimeError("incorrect warm-up result")
        for i in range(repeat):
            offset = i % len(keys)
            for key in keys[offset:] + keys[:offset]:
                start = perf_counter_ns()
                answer = run(key)
                times[key].append((perf_counter_ns()-start) / 1e6)
                if answer != reference:
                    raise RuntimeError(f"incorrect result from {key}")
                del answer
        for key in keys:
            tracemalloc.start()
            try:
                answer = run(key)
                _, peak = tracemalloc.get_traced_memory()
            finally:
                tracemalloc.stop()
            if answer != reference:
                raise RuntimeError(f"incorrect allocation sample from {key}")
            del answer
            row[key] = dict(median_ms=median(times[key]), samples_ms=times[key],
                            db_peak_bytes=readers[key].memory_stats["peak"], python_peak_bytes=peak)
    row["speedup"] = row["recompute"]["median_ms"] / row["native"]["median_ms"]
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repeat", type=int, default=6)
    parser.add_argument("--vertices", type=int, default=4096)
    parser.add_argument("--output", type=Path)
    opt = parser.parse_args()
    if not 1 <= opt.repeat <= 10000:
        parser.error("use 1..10000 repeats")
    if not 1024 <= opt.vertices <= 65536 or opt.vertices % 1024:
        parser.error("use a multiple of 1024 in 1024..65536 vertices")
    ids = [(i * 100000007) % 2147483647 - 1073741824 for i in range(opt.vertices)]
    rows = []
    with tempfile.TemporaryDirectory() as work:
        path = Path(work) / "scattered.dsix"
        edges = fixture(path, ids, 128 << 20)
        meta = dict(vertices=len(ids), edges=edges, repeat=opt.repeat, memory_mib=128,
                    platform=platform.platform(), python=platform.python_version(),
                    module_sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest())
        for n, way, paths in ((2, "either", False), (4, "either", False), (16, "either", False),
                              (64, "either", False), (64, "out", False),
                              (64, "either", True), (64, "out", True)):
            row = measure(path, ids, n, way, paths, opt.repeat)
            rows.append(row)
            print(f"{n:2} {way:6} {'paths' if paths else 'labels':6}  "
                  f"shared {row['native']['median_ms']:8.3f} ms  "
                  f"portable {row['python']['median_ms']:8.3f} ms  "
                  f"recompute {row['recompute']['median_ms']:8.3f} ms  {row['speedup']:.2f}x", flush=True)
    if opt.output:
        opt.output.write_text(json.dumps(dict(metadata=meta, results=rows), indent=2) + "\n")


if __name__ == "__main__":
    main()
