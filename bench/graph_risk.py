"""Measure independent closures on a fixed indexed snapshot, including Python conversion."""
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
from examples.graph_impact import graph_impact
from examples.graph_risk import rank_closures


METHODS = ("native", "python", "independent")
MEMORY = 128 << 20


def separate(db, sources, targets, direction, candidates, work):
    """Use one full native before/after comparison per candidate as the reference."""
    rows = []
    baseline = None
    for kind, collection in (("vertex", candidates.vertices), ("edge", candidates.edges)):
        for ident in collection:
            closed = Closures(vertices=[ident]) if kind == "vertex" else Closures(edges=[ident])
            result = graph_impact(db, sources, targets, closures=closed, backup=True,
                                  direction=direction, backend="native")
            counts = result["assigned_before"], result["protected_before"]
            if baseline is not None and counts != baseline:
                raise RuntimeError("baseline changed on a fixed snapshot")
            baseline = counts
            rows.append(dict(kind=kind, id=ident, lost=len(result["lost_targets"]),
                             newly_exposed=len(result["newly_exposed_targets"]),
                             lost_both=len(result["lost_both_targets"]), changed_source=result["changed_source"],
                             higher_cost=result["higher_cost"], extra_cost=result["extra_cost"]))
    rows.sort(key=lambda r: (-r["lost"], -r["newly_exposed"], -r["extra_cost"],
                             -r["changed_source"], r["kind"], r["id"]))
    return dict(schema_version=1, direction=direction, max_cost=None, requested=len(targets),
                assigned_before=baseline[0], protected_before=baseline[1], work=work, ranking=rows)


def measure(path, ids, edges, candidates, direction, stride, repeat):
    seeds, goals = ids[::64], ids[::stride]
    count = len(candidates.vertices) + len(candidates.edges)
    # This fixture has no loops, NULL weights or dangling edges.
    arcs = edges * (2 if direction == "either" else 1)
    work = (1 + count) * (len(ids) + arcs + len(seeds) + len(goals))
    times = {key: [] for key in METHODS}
    row = dict(direction=direction, sources=len(seeds), targets=len(goals), stride=stride, work=work)
    with ExitStack() as stack:
        readers = {key: stack.enter_context(dsadb.connect(snapshot=str(path), memory_limit=MEMORY))
                   for key in METHODS}

        def run(key):
            if key == "independent":
                return separate(readers[key], seeds, goals, direction, candidates, work)
            return rank_closures(readers[key], seeds, goals, direction=direction, backend=key,
                                 candidates=candidates, max_work=work)

        expected = run("independent")
        for key in ("native", "python"):
            if run(key) != expected:
                raise RuntimeError(f"warmup mismatch for {key}")
        row.update(assigned=expected["assigned_before"], protected=expected["protected_before"],
                   worst=expected["ranking"][0], checksum=hashlib.sha256(
                       json.dumps(expected, sort_keys=True).encode()).hexdigest())
        for i in range(repeat):
            offset = i % len(METHODS)
            for key in METHODS[offset:] + METHODS[:offset]:
                start = perf_counter_ns()
                result = run(key)
                times[key].append((perf_counter_ns() - start) / 1e6)
                if result != expected:
                    raise RuntimeError(f"result mismatch for {key}")
                del result
        for key in METHODS:
            tracemalloc.start()
            try:
                result = run(key)
                _, peak = tracemalloc.get_traced_memory()
            finally:
                tracemalloc.stop()
            if result != expected:
                raise RuntimeError(f"memory sample mismatch for {key}")
            del result
            row[key] = dict(median_ms=median(times[key]), samples_ms=times[key],
                            db_peak_bytes=readers[key].memory_stats["peak"], python_peak_bytes=peak)
    for key in ("python", "independent"):
        row[key + "_over_native"] = row[key]["median_ms"] / row["native"]["median_ms"]
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vertices", type=int, default=2048)
    parser.add_argument("--candidates", type=int, default=16)
    parser.add_argument("--repeat", type=int, default=6)
    parser.add_argument("--output", type=Path)
    opt = parser.parse_args()
    if not 1024 <= opt.vertices <= 16384 or opt.vertices % 1024:
        parser.error("use a multiple of 1024 in 1024..16384 vertices")
    if not 2 <= opt.candidates <= 256:
        parser.error("use 2..256 candidates")
    if not 1 <= opt.repeat <= 10000:
        parser.error("use 1..10000 repeats")
    ids = [(i * 100000007) % 2147483647 - 1073741824 for i in range(opt.vertices)]
    # Include depots, intermediate vertices, forward roads and shortcuts.
    nv = opt.candidates // 2
    ne = opt.candidates - nv
    candidates = Closures(vertices=[ids[(i * 137) % len(ids)] for i in range(nv)],
                          edges=[3 * (i * (len(ids) - 16) // ne) + 2 * (i % 2) for i in range(ne)])
    rows = []
    with tempfile.TemporaryDirectory() as work:
        path = Path(work) / "risk.dsix"
        edges = fixture(path, ids, MEMORY)
        meta = dict(vertices=len(ids), edges=edges, repeat=opt.repeat, memory_mib=MEMORY >> 20,
                    candidate_vertices=candidates.vertices, candidate_edges=candidates.edges,
                    platform=platform.platform(), python=platform.python_version(),
                    module_sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest())
        for stride in (1, 32):
            for direction in ("out", "in", "either"):
                row = measure(path, ids, edges, candidates, direction, stride, opt.repeat)
                rows.append(row)
                print(f"{direction:6} {row['targets']:5d} targets  " +
                      "  ".join(f"{key} {row[key]['median_ms']:.3f} ms" for key in METHODS), flush=True)
    if opt.output:
        opt.output.write_text(json.dumps(dict(metadata=meta, results=rows), indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
