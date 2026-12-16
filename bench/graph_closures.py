"""One closure comparison versus two independent reads of a fixed snapshot."""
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
from examples.graph_closures import Closures
from examples.graph_weighted import (BackupChange, BackupPathChange, Change, PathChange, compare_paths,
                                     compare_sources, nearest_paths, nearest_sources,
                                     nearest_two_paths, nearest_two_sources)


def measure(path, ids, closed, direction, paths, backup, repeat):
    seeds = ids[::64]
    goals = ids[3::8] if paths else ids
    query = compare_paths if paths else compare_sources
    baseline = nearest_paths if paths else nearest_sources
    change = PathChange if paths else Change
    if backup:
        baseline = nearest_two_paths if paths else nearest_two_sources
        change = BackupPathChange if paths else BackupChange
    methods = ("native", "python", "two_reads")
    times = {key: [] for key in methods}
    row = dict(direction=direction, paths=paths, backup=backup, targets=len(goals), sources=len(seeds))
    with ExitStack() as stack:
        readers = {key: stack.enter_context(dsadb.connect(snapshot=str(path), memory_limit=128 << 20))
                   for key in methods}

        def run(key):
            db = readers[key]
            if key == "two_reads":
                before = baseline(db, seeds, goals, direction=direction, backend="native")
                after = baseline(db, seeds, goals, direction=direction, backend="native", closures=closed)
                return [change(a, b) for a, b in zip(before, after)]
            return query(db, seeds, goals, direction=direction, closures=closed, backend=key, backup=backup)

        expected = run("two_reads")
        if len(expected) != len(goals) or any(run(key) != expected for key in methods[:2]):
            raise RuntimeError("incorrect warmup result")
        row["lost"] = sum(a is not None and b is None for a, b in expected)
        row["changed_and_served"] = sum(b is not None and a != b for a, b in expected)
        for i in range(repeat):
            offset = i % len(methods)
            for key in methods[offset:] + methods[:offset]:
                start = perf_counter_ns()
                result = run(key)
                times[key].append((perf_counter_ns()-start) / 1e6)
                if result != expected:
                    raise RuntimeError(f"incorrect result from {key}")
                del result
        for key in methods:
            tracemalloc.start()
            try:
                result = run(key)
                _, peak = tracemalloc.get_traced_memory()
            finally:
                tracemalloc.stop()
            if result != expected:
                raise RuntimeError(f"incorrect allocation sample from {key}")
            del result
            row[key] = dict(median_ms=median(times[key]), samples_ms=times[key],
                            db_peak_bytes=readers[key].memory_stats["peak"], python_peak_bytes=peak)
    row["speedup"] = row["two_reads"]["median_ms"] / row["native"]["median_ms"]
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vertices", type=int, default=4096)
    parser.add_argument("--repeat", type=int, default=9)
    parser.add_argument("--output", type=Path)
    opt = parser.parse_args()
    if not 1024 <= opt.vertices <= 65536 or opt.vertices % 1024:
        parser.error("use a multiple of 1024 in 1024..65536 vertices")
    if not 1 <= opt.repeat <= 10000:
        parser.error("use 1..10000 repeats")
    ids = [(i * 100000007) % 2147483647 - 1073741824 for i in range(opt.vertices)]
    # Remove transit vertices, some depots and selected forward links.
    closed = Closures(vertices=ids[1::32] + ids[128::256], edges=range(6, 3 * len(ids), 96))
    rows = []
    with tempfile.TemporaryDirectory() as work:
        path = Path(work) / "scattered.dsix"
        edges = fixture(path, ids, 128 << 20)
        meta = dict(vertices=len(ids), edges=edges, repeat=opt.repeat, memory_mib=128,
                    closed_vertices=len(closed.vertices), closed_edges=len(closed.edges),
                    platform=platform.platform(), python=platform.python_version(),
                    module_sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest())
        for backup in (False, True):
            for paths in (False, True):
                for direction in ("out", "in", "either"):
                    row = measure(path, ids, closed, direction, paths, backup, opt.repeat)
                    rows.append(row)
                    print(f"{'backup' if backup else 'single':6} {direction:6} {'paths' if paths else 'labels':6}  "
                          f"shared {row['native']['median_ms']:8.3f} ms  "
                          f"portable {row['python']['median_ms']:8.3f} ms  "
                          f"two reads {row['two_reads']['median_ms']:8.3f} ms  {row['speedup']:.2f}x", flush=True)
    if opt.output:
        opt.output.write_text(json.dumps(dict(metadata=meta, results=rows), indent=2) + "\n")


if __name__ == "__main__":
    main()
