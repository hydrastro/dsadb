"""End-to-end graph API measurements on the same indexed DSADB snapshots."""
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
from examples.graph_paths import DDL
from examples.graph_queries import component_count, component_sizes, components, connected
from examples.graph_weighted import Nearest, cheapest_paths, costs_from, minimum_costs, nearest_paths, nearest_sources


def fixture(path, ids, budget):
    # A chain, reverse unit edges within 16-vertex groups, and equal-cost
    # 16-step shortcuts. Every forward distance is its index difference.
    def edges():
        for i in range(len(ids) - 1):
            yield 3*i, ids[i], ids[i+1], 1
            if (i+1) % 16:
                yield 3*i+1, ids[i+1], ids[i], 1
            if i+16 < len(ids):
                yield 3*i+2, ids[i], ids[i+16], 16

    with dsadb.connect(memory_limit=budget) as db:
        for sql in DDL:
            db.execute(sql)
        db.execute("BEGIN")
        db.executemany("INSERT INTO graph_vertex VALUES(?,NULL)", ((v,) for v in ids))
        db.executemany("INSERT INTO graph_edge VALUES(?,?,?,NULL,?)", edges())
        db.execute("COMMIT")
        db.save_indexed(path)
        return db.execute("SELECT COUNT(*) FROM graph_edge")[0][0]


def queries(ids):
    n = len(ids)
    goals = [(ids[0], v) for v in ids]
    starts = [(v, ids[-1]) for v in ids]
    # Keep path output manageable while spanning the full range of costs.
    sample = sorted({i * (n-1) // 31 for i in range(32)})
    sizes = sorted((min(ids[i:i+16]), len(ids[i:i+16])) for i in range(0, n, 16))
    smallest = min(ids)
    yield "weak labels", components, (), {}, [(v, smallest) for v in sorted(ids)]
    yield "strong sizes", component_sizes, (), {"mode": "strong"}, sizes
    yield "strong count", component_count, (), {"mode": "strong"}, len(sizes)
    yield "strong pairs", connected, (goals,), {"mode": "strong"}, [i < 16 for i in range(n)]
    yield "costs from start", costs_from, (ids[0],), {}, sorted(zip(ids, range(n)))
    yield "costs from one", minimum_costs, (goals,), {}, list(range(n))
    yield "costs to one", minimum_costs, (starts,), {}, list(reversed(range(n)))
    seeds = ids[::64]
    winners = [Nearest(v, ids[i-i%64], i%64, i%64//16+i%16) for i, v in enumerate(ids)]
    yield "nearest all", nearest_sources, (seeds,), {}, sorted(winners)
    yield "nearest selected", nearest_sources, (seeds, ids), {}, winners
    yield "nearest routes", nearest_paths, (seeds, [ids[i] for i in sample]), {}, [i%64 for i in sample]
    yield "paths from one", cheapest_paths, ([goals[i] for i in sample],), {}, sample
    yield "paths to one", cheapest_paths, ([starts[i] for i in sample],), {}, [n-1-i for i in sample]


def measure(path, budget, repeat, spec, first):
    name, fn, args, kwargs, expected = spec
    backends = ("native", "python")
    times = {key: [] for key in backends}
    result = {}
    with ExitStack() as stack:
        readers = {key: stack.enter_context(dsadb.connect(snapshot=str(path), memory_limit=budget))
                   for key in backends}

        def run(key):
            return fn(readers[key], *args, backend=key, **kwargs)

        reference = run("python")
        known = [r.cost for r in reference] if fn in (cheapest_paths, nearest_paths) else reference
        if known != expected or run("native") != reference:
            raise RuntimeError(f"warm-up mismatch for {name}")
        for round_no in range(repeat):
            order = backends[::-1] if (round_no+first) % 2 else backends
            for key in order:
                start = perf_counter_ns()
                answer = run(key)
                times[key].append((perf_counter_ns()-start)/1e6)
                if answer != reference:
                    raise RuntimeError(f"result mismatch for {key} {name}")
                del answer
        for key in backends:
            # Separate untimed allocator measurement. Each reader has seen
            # only this case. Engine peak includes open and the statement.
            tracemalloc.start()
            try:
                answer = run(key)
                _, peak = tracemalloc.get_traced_memory()
            finally:
                tracemalloc.stop()
            if answer != reference:
                raise RuntimeError("allocation sample produced different answers")
            del answer
            result[key] = dict(median_ms=median(times[key]), samples_ms=times[key],
                               db_peak_bytes=readers[key].memory_stats["peak"], python_peak_bytes=peak)
    if fn in (nearest_sources, nearest_paths):
        counts = dict(sources=len(args[0]), requests=len(args[1]) if len(args) > 1 else 0)
    else:
        counts = dict(requests=len(args[0]) if args and isinstance(args[0], list) else 1)
    return dict(case=name, **counts, **result,
                speedup=result["python"]["median_ms"]/result["native"]["median_ms"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vertices", type=int, default=10000)
    parser.add_argument("--repeat", type=int, default=7)
    parser.add_argument("--memory-mib", type=int, default=128)
    parser.add_argument("--output", type=Path)
    opt = parser.parse_args()
    if not 2 <= opt.vertices <= 10**6 or not 1 <= opt.repeat <= 10000 or not 1 <= opt.memory_mib <= 4095:
        parser.error("use 2..1000000 vertices, 1..10000 repeats and 1..4095 MiB")
    budget = opt.memory_mib * 1024**2
    n = opt.vertices
    meta = dict(vertices=n, repeat=opt.repeat, memory_mib=opt.memory_mib, python=platform.python_version(),
                platform=platform.platform(), module_sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest())
    results = []
    with tempfile.TemporaryDirectory() as work:
        for shape in ("dense", "scattered"):
            path = Path(work) / (shape + ".dsix")
            ids = ([i-n//2 for i in range(n)] if shape == "dense" else
                   [(i*100000007) % 2147483647 - 1073741824 for i in range(n)])
            edge_count = fixture(path, ids, budget)
            for spec in queries(ids):
                row = measure(path, budget, opt.repeat, spec, len(results))
                results.append(dict(shape=shape, edges=edge_count, **row))
                print(f"{shape:9} {row['case']:15}  C {row['native']['median_ms']:8.3f} ms  "
                      f"Python {row['python']['median_ms']:8.3f} ms  {row['speedup']:.2f}x", flush=True)
    if opt.output:
        opt.output.write_text(json.dumps(dict(metadata=meta, results=results), indent=2) + "\n")


if __name__ == "__main__":
    main()
