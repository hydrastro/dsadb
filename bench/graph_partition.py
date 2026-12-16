"""Measure C and Python components on identical indexed DSADB snapshots."""
import argparse
from contextlib import closing
import hashlib
import json
from pathlib import Path
import platform
from statistics import median
import subprocess
import sys
import tempfile
from time import perf_counter_ns

from graph_components import graph, connection
from examples.graph_components import weakly_connected_components
from examples.graph_dependencies import strongly_connected_components


def fixture(shape, n, width):
    if shape == "sparse":
        # Odd multipliers permute 32-bit IDs. Same topology as the dense ring.
        vs = [((i * 2654435761) % 2**32) - 2**31 for i in range(n)]
        es = [(((i * 2246822519) % 2**32) - 2**31, v, vs[i-1]) for i, v in enumerate(vs)]
        weak = [(v, -(2**31)) for v in sorted(vs)]
        return vs, es, {"weak": weak, "strong": weak}
    vs, es, weak = graph({"cliques": "clusters", "ring": "chain"}.get(shape, shape), n, width)
    if shape == "cliques":
        es += [(-i-1, b, a) for i, a, b in es]
    if shape == "ring":
        es.append((n-1, vs[0], vs[-1]))
    strong = weak if shape in ("ring", "cliques") else [(v, v) for v in vs]
    return vs, es, {"weak": weak, "strong": strong}


def native(path, options, mode, expected):
    cmd = [str(options.runner.resolve()), str(path), mode, str(options.repeat), str(options.memory_mib)]
    samples = []
    groups = len({v for _, v in expected})
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True) as proc:
        try:
            for i in range(options.repeat + 1):
                line = proc.stdout.readline()
                if not line:
                    raise RuntimeError("native benchmark ended early")
                elapsed, peak, count = line.split()
                if int(count) != groups:
                    raise RuntimeError("native component count differs")
                for v, label in expected:
                    if proc.stdout.readline() != f"{v} {label}\n":
                        raise RuntimeError(f"native result differs at vertex {v}")
                if proc.stdout.readline() != "end\n":
                    raise RuntimeError("native returned additional rows")
                if i:
                    samples.append(float(elapsed))
            if proc.stdout.read() or proc.wait():
                raise RuntimeError("native benchmark failed")
        except BaseException:
            proc.kill()
            raise
    return dict(median_ms=median(samples), samples_ms=samples, db_peak_bytes=int(peak))


def portable(path, options, mode, expected):
    import dsadb
    samples = []
    fn = weakly_connected_components if mode == "weak" else strongly_connected_components
    with closing(dsadb.connect(snapshot=str(path), memory_limit=options.memory_mib * 1024**2)) as db:
        for i in range(options.repeat + 1):
            start = perf_counter_ns()
            labels = fn(db)
            elapsed = (perf_counter_ns() - start) / 1e6
            if labels != expected:
                raise RuntimeError("Python result differs")
            if i:
                samples.append(elapsed)
            del labels
    return dict(median_ms=median(samples), samples_ms=samples)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=Path("build/bench-graph-partition"))
    parser.add_argument("--vertices", type=int, default=4096)
    parser.add_argument("--cluster-size", type=int, default=12)
    parser.add_argument("--repeat", type=int, default=7)
    parser.add_argument("--memory-mib", type=int, default=64)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--html", type=Path, help="write standalone comparison charts")
    opt = parser.parse_args()
    if opt.output and opt.html and opt.output.resolve() == opt.html.resolve():
        parser.error("choose separate files for HTML and JSON")
    if not 1 <= opt.vertices <= 2**31 or opt.cluster_size < 2:
        parser.error("use positive vertex counts and a cluster size of at least two")
    if not 1 <= opt.memory_mib <= 4095 or not 1 <= opt.repeat <= 10000:
        parser.error("memory must be 1..4095 MiB and repeats 1..10000")
    import dsadb
    meta = dict(vertices=opt.vertices, repeat=opt.repeat, cluster_size=opt.cluster_size,
                memory_mib=opt.memory_mib, python=platform.python_version(), platform=platform.platform(),
                native_sha256=hashlib.sha256(opt.runner.read_bytes()).hexdigest(),
                dsadb_module_sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest())
    results = []
    for shape in ("chain", "star", "isolates", "ring", "sparse", "clusters", "cliques"):
        vs, es, expected = fixture(shape, opt.vertices, opt.cluster_size)
        with tempfile.TemporaryDirectory() as work:
            snapshot = Path(work) / "fixture.dsix"
            with connection("resident", vs, es, opt.memory_mib * 1024**2) as db:
                db.save_indexed(snapshot)
            for mode, labels in expected.items():
                # Alternate execution order across graph families and modes.
                jobs = [("native", native), ("python", portable)]
                if (len(results) // 2 + len(results)) % 2:
                    jobs.reverse()
                timings = {name: fn(snapshot, opt, mode, labels) for name, fn in jobs}
                result = dict(shape=shape, mode=mode, vertices=len(vs), edges=len(es),
                              components=len({v for _, v in labels}), **timings)
                results.append(result)
                print(f"{shape:9} {mode:6}  native {timings['native']['median_ms']:8.3f} ms  "
                      f"Python {timings['python']['median_ms']:8.3f} ms", file=sys.stderr)
    report = dict(metadata=meta, results=results)
    if opt.html:
        from graph_partition_report import render
        opt.html.write_text(render(report), encoding="utf-8")
    output = json.dumps(report, indent=2)
    if opt.output:
        opt.output.write_text(output + "\n", encoding="utf-8")
    else:
        print(output)


if __name__ == "__main__":
    main()
