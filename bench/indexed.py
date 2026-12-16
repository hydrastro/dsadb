#!/usr/bin/env python3
"""Measure a fresh paged open plus one verified lookup, including CLI startup."""
import argparse
from datetime import datetime
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import tempfile
import time

FORMATS = {"DSDB": "--save", "DSIX": "--save-indexed"}


def invoke(binary, *args):
    start = time.perf_counter_ns()
    run = subprocess.run([binary, *args], input="", capture_output=True, text=True)
    ms = (time.perf_counter_ns() - start) / 1e6
    if run.returncode:
        raise RuntimeError(run.stderr.strip())
    counters = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", run.stderr)}
    return run.stdout.splitlines(), ms, counters


def measure(a, n, work, raw):
    paths = {name: work / (name + ".snap") for name in FORMATS}
    step = 7919
    while math.gcd(n, step) != 1:
        step += 1
    key_expr = ("value" if a.layout == "dense" else
                f"CAST((CAST(value - 1 AS BIGINT)*{step})%{n}+1 AS INTEGER)")
    setup = ("CREATE TABLE t(k INT PRIMARY KEY, payload INT); "
             f"INSERT INTO t SELECT {key_expr}, ({key_expr})%997 FROM generate_series(1,{n})")
    build = {}
    for name, flag in FORMATS.items():
        _, elapsed, _ = invoke(a.binary, "--memory-limit", str(a.memory_mib * 2**20),
                               flag, paths[name], "-e", setup)
        build[name] = elapsed
    # Fresh processes, same OS page cache. Alternate which format goes first.
    samples = {name: [] for name in FORMATS}
    for r in range(a.repeat + 1):
        key = 1 + ((r + 1) * step) % n
        order = list(FORMATS)
        if r % 2:
            order.reverse()
        for name in order:
            lines, elapsed, stats = invoke(
                a.binary, "--paged", "--load", paths[name], "--scan-stats", "--memory-stats",
                "--memory-limit", str(a.memory_mib * 2**20), "-e",
                f"SELECT payload FROM t WHERE k={key}")
            if lines != ["payload", str(key % 997)]:
                raise RuntimeError(f"wrong result from {name} for key {key}: {lines}")
            if not r:
                continue
            if name == "DSIX" and (stats["key_probes"] != 1 or stats["base_rows"] != 1):
                raise RuntimeError("indexed lookup unexpectedly scanned")
            sample = dict(rows=n, format=name, repeat=r, key=key, elapsed_ms=elapsed, **stats)
            raw.write(json.dumps(sample) + "\n")
            samples[name].append(sample)
    for name, values in samples.items():
        medians = {k: statistics.median(v[k] for v in values)
                   for k in values[0] if k not in ("format", "repeat", "key", "rows")}
        yield dict(rows=n, format=name, file_bytes=paths[name].stat().st_size,
                   create_and_save_ms=build[name], **medians)


def plot(path, results, layout, *, live=False):
    # Shared linear scale within each panel. Labels retain exact small values.
    metrics = [("elapsed_ms", "Open + point · ms", 1),
               ("memory_peak", "Engine peak · KiB", 1024),
               ("file_bytes", "File · KiB", 1024)]
    subject = "Live database" if live else "Snapshot"
    if live:
        metrics[-1] = ("file_bytes", "Store · KiB", 1024)
    height = 172 + len(results) * 31 + 18 * (len(results) // 2)
    svg = [f'<svg xmlns="http://www.w3.org/2000/svg" width="1040" height="{height}" '
           f'viewBox="0 0 1040 {height}">',
           '<rect width="100%" height="100%" fill="#fafbfc"/>',
           '<g fill="#132f3d" font-family="system-ui,sans-serif" font-size="14">',
           f'<text x="24" y="36" font-size="23" font-weight="650">{subject} reopen cost · {layout} keys</text>',
           '<text x="24" y="63">Fresh CLI process per hit · warm OS cache · median time and peak memory</text>',
           '<text x="24" y="99" font-weight="600">Rows</text>']
    for j, (field, title, divisor) in enumerate(metrics):
        x = 186 + j * 280
        svg.append(f'<text x="{x}" y="99" font-weight="600">{title}</text>')
        high = max(r[field] for r in results)
        for i, row in enumerate(results):
            y = 131 + i * 31 + i // 2 * 18
            color = "#385781" if row["format"] in ("DSDB", "Plain") else "#00836f"
            if not j:
                if i % 2 == 0:
                    svg.append(f'<text x="24" y="{y}">{row["rows"]:,}</text>')
                svg.append(f'<text x="118" y="{y}" fill="{color}">{row["format"]}</text>')
            width = 171 * row[field] / high
            label = f'{row[field] / divisor:,.2f}'
            svg.append(f'<rect x="{x}" y="{y-13}" width="{width:.2f}" height="15" rx="2" fill="{color}"/>')
            svg.append(f'<text x="{x+width+6:.2f}" y="{y}">{label}</text>')
    legend = ("Plain  ordinary paged replay    ·    Tree  live index and WAL replay    ·    Store includes WAL file length" if live else
              "DSDB  ordinary paged snapshot    ·    DSIX  snapshot with persisted row-ID and integer primary-key indexes")
    svg += [f'<text x="24" y="{height-23}">{legend}</text>', '</g></svg>']
    path.write_text("\n".join(svg), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default=os.environ.get("DSADB_BIN", "build/dsadb"))
    parser.add_argument("--rows", nargs="+", type=int, default=[1000, 10000, 100000])
    parser.add_argument("--layout", choices=["dense", "permuted"], default="dense",
                        help="primary key order on disk")
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--memory-mib", type=int, default=256)
    parser.add_argument("--output", type=Path)
    a = parser.parse_args()
    if min(*a.rows, a.repeat, a.memory_mib) < 1:
        parser.error("use positive rows, repeat and memory-mib")
    output = a.output or Path("bench/results") / datetime.now().strftime("indexed-%Y%m%d-%H%M%S-%f")
    output.mkdir(parents=True, exist_ok=False)
    print(output, flush=True)
    metadata = dict(platform=platform.platform(), binary_sha256=hashlib.sha256(Path(a.binary).read_bytes()).hexdigest(),
                    revision=os.getenv("DSADB_REVISION"), dsa=os.getenv("DSADB_DSA_REVISION"),
                    rows=a.rows, layout=a.layout, repeat=a.repeat, memory_mib=a.memory_mib,
                    workload="fresh process + paged open + one primary key hit + close, OS cache not flushed")
    (output / "manifest.json").write_text(json.dumps(metadata, indent=2) + "\n")
    results = []
    with (output / "samples.jsonl").open("w") as raw, (output / "summary.jsonl").open("w") as summary:
        for n in a.rows:
            with tempfile.TemporaryDirectory() as work:
                for row in measure(a, n, Path(work), raw):
                    results.append(row)
                    summary.write(json.dumps(row) + "\n")
                    print(f'{n:>9,}  {row["format"]}  {row["elapsed_ms"]:8.3f} ms  '
                          f'peak {row["memory_peak"]:,.0f} B  file {row["file_bytes"]:,} B')
    plot(output / "reopen.svg", results, a.layout)
    print("All point answers agree. Plot saved to", output / "reopen.svg")


if __name__ == "__main__":
    main()
