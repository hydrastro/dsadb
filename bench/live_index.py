#!/usr/bin/env python3
"""Compare ordinary and indexed recovery on the same disposable live database."""
import argparse
import base64
from datetime import datetime
import hashlib
import html
import json
import math
import os
from pathlib import Path
import platform
import random
import statistics
import tempfile

from indexed import invoke, plot


def probe(binary, db, mode, key, memory):
    # Only ever move files in this benchmark's private temporary directory.
    index = db / "dsadb.idx"
    parked = db.parent / "parked.idx"
    if mode == "Plain":
        index.rename(parked)
    try:
        return invoke(binary, "--database", db, "--paged", "--scan-stats", "--memory-stats",
                      "--memory-limit", memory, "-e", f"SELECT payload FROM t WHERE k={key}")
    finally:
        if mode == "Plain":
            parked.rename(index)


def measure(a, n, layout, db, raw):
    step = 7919
    while math.gcd(n, step) != 1:
        step += 1
    expr = ("value" if layout == "dense" else
            f"CAST((CAST(value - 1 AS BIGINT)*{step})%{n}+1 AS INTEGER)")
    setup = ("CREATE TABLE t(k INT PRIMARY KEY, payload INT); "
             f"INSERT INTO t SELECT {expr}, ({expr})%997 FROM generate_series(1,{n})")
    memory = str(a.memory_mib * 2**20)
    base = (a.binary, "--database", db, "--memory-limit", memory)
    _, build_ms, _ = invoke(*base, "--vacuum-indexed", "-e", setup)
    idx_size = (db / "dsadb.idx").stat().st_size
    # Sample independently of the insertion permutation. Stepping through
    # keys with the permutation's own stride would touch only the first page.
    rng = random.Random(a.seed + n)
    for changes in a.changes:
        ids = rng.sample(range(1, n + 1), min(n, changes + a.repeat + 1))
        keys, unaffected = ids[:changes], ids[changes:]
        if changes:
            edits = "".join(f"UPDATE t SET payload=-k WHERE k={k};" for k in keys)
            invoke(*base, "-e", "BEGIN;" + edits + "COMMIT")
        size = sum(p.stat().st_size for p in db.iterdir() if p.is_file())
        samples = {"Plain": [], "Tree": []}
        # One excluded warmup pair. Counterbalance order separately for each key class.
        for r in range(a.repeat + 1):
            if changes and r % 2:
                key = keys[(r // 2) % changes]
            else:
                key = unaffected[r % len(unaffected)]
            updated = bool(changes and r % 2)
            expected = -key if updated else key % 997
            for mode in (list(reversed(samples)) if (r // 2) % 2 else samples):
                lines, elapsed, stats = probe(a.binary, db, mode, key, memory)
                if lines != ["payload", str(expected)]:
                    raise RuntimeError(f"wrong {mode} result for key {key}: {lines}")
                if mode == "Tree":
                    if (stats["key_probes"] != 1 or stats["base_rows"] != 1 or
                            stats["tail_updates"] != changes or stats["changed_slots"] != changes):
                        raise RuntimeError(f"unexpected recovery counters: {stats}")
                elif "index_base_serial" in stats:
                    raise RuntimeError("baseline still used the index")
                if r:
                    sample = dict(repeat=r, key=key, updated=updated, elapsed_ms=elapsed, **stats)
                    raw.write(json.dumps(dict(rows=n, layout=layout, changes=changes,
                                              format=mode, **sample)) + "\n")
                    samples[mode].append(sample)
        for mode, series in samples.items():
            medians = {k: statistics.median(v[k] for v in series)
                       for k in series[0] if k not in ("repeat", "key", "updated")}
            yield dict(rows=n, layout=layout, changes=changes, format=mode,
                       file_bytes=size - (idx_size if mode == "Plain" else 0),
                       sidecar_bytes=idx_size if mode == "Tree" else 0,
                       create_and_vacuum_ms=build_ms, **medians)


def write_report(out, meta, panels):
    """Self-contained offline comparison with its original measurements."""
    rows = [json.loads(v) for v in (out / "summary.jsonl").read_text().splitlines()]
    pairs = list(zip(rows[::2], rows[1::2]))
    pairs.sort(key=lambda pair: (-pair[0]["rows"], -pair[0]["changes"], pair[0]["layout"]))
    table = []
    for plain, tree in pairs:
        ratio = plain["elapsed_ms"] / tree["elapsed_ms"]
        table.append(
            f'<tr><th>{plain["layout"].title()}</th><td>{plain["rows"]:,}</td><td>{plain["changes"]}</td>'
            f'<td>{plain["elapsed_ms"]:.3f}</td><td>{tree["elapsed_ms"]:.3f}</td>'
            f'<td class="{"up" if ratio >= 1 else "down"}">{ratio:.2f}×</td>'
            f'<td>{tree["sidecar_bytes"]/1024:,.0f}</td>'
            f'<td>{plain["memory_peak"]/1024:,.1f} → {tree["memory_peak"]/1024:,.1f}</td></tr>')
    links = []
    for name in ("samples.jsonl", "summary.jsonl", "manifest.json"):
        data = base64.b64encode((out / name).read_bytes()).decode("ascii")
        links.append(f'<a href="data:application/octet-stream;base64,{data}" download="{name}">{name}</a>')
    count = len(rows) * meta["repeat"]
    page = """<!doctype html>
<html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>DSADB · Live index</title>
<style>
*{box-sizing:border-box}body{margin:auto;max-width:1090px;padding:2rem 1rem 4rem;color:#132f3d;
font:16px/1.53 system-ui,sans-serif;background:#fff}header{border-top:5px solid #00836f;padding-top:1.6rem}
b{color:#006d5c;font-size:.81rem;letter-spacing:.13em}h1{font-size:clamp(2rem,4vw,3rem);
line-height:1.1;margin:.5rem 0}h2{font-size:1.35rem;margin:1.8rem 0 .4rem}p{max-width:87ch}
section{overflow:auto}table{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums;
font-size:.91rem;white-space:nowrap}thead{background:#19384b;color:white}th,td{text-align:right;
padding:.6rem .8rem;border-bottom:1px solid #e1e9ed}th:first-child{text-align:left}
tbody tr:hover{background:#eff6f6}.up{font-weight:bold;color:#006d5c}.down{font-weight:bold;color:#a05422}
a{display:inline-block;background:#e6f4f1;color:#005c50;padding:.5rem .85rem;
text-underline-offset:.2rem;margin:.25rem .4rem .25rem 0;border-radius:.3rem}
svg{max-width:100%;height:auto;min-width:770px}details{border-bottom:1px solid #c9d9db;padding:.6rem 0}
summary{font-weight:600;cursor:pointer;padding:.3rem 0}code{overflow-wrap:anywhere}
@media print{body{padding:0}section{overflow:visible}svg{min-width:0}details{break-inside:avoid}
table{font-size:8pt}td,th{padding:.35rem}nav{display:none}}
</style><header><b>DSADB &nbsp; / &nbsp; STORAGE BENCHMARK</b>
<h1>Reopening a live database</h1>"""
    page += (f'<p>{count:,} timed, verified point queries · {meta["repeat"]} trials per configuration · '
             f'{len(meta["layouts"])} key layout(s) · seed {meta["seed"]}</p></header>'
             '<p>Each query starts a new process, opens the same live store in paged mode, reads one '
             'integer by primary key and closes. Plain replay runs with the index file set aside. '
             'Tree uses the persisted B+ tree and replays subsequent commits.</p>'
             '<h2>Median time and storage cost</h2>'
             '<section><table><thead><tr><th>Keys</th><th>Rows</th><th>Edits</th><th>Plain ms</th>'
             '<th>Tree ms</th><th>Plain / Tree</th><th>Index KiB</th><th>Peak KiB · plain → tree</th>'
             '</tr></thead><tbody>' + "".join(table) + '</tbody></table></section>'
             '<p>Ratios above 1× favor the tree. The index column shows the additional file length. '
             'Dense keys follow insertion order and can share index entries. Permuted keys usually '
             'need more entries. Peak memory counts the engine’s tracked allocations.</p>'
             '<h2>Breakdown by layout and updates</h2>')
    for i, (layout, edits, svg) in enumerate(panels):
        page += (f'<details{" open" if not i else ""}><summary>{layout.title()} keys · {edits} updates</summary>'
                 f'<section>{svg}</section></details>')
    page += ('<h2>Method and measurements</h2>'
             '<p>The first pair warms the OS cache and is excluded. The test varies reader order. '
             'The update workload commits the edits in one transaction, then alternates changed '
             'and unchanged keys. Times include process startup and shutdown. Store lengths include '
             'the WAL, which can be preallocated. Each plot uses independent linear scales. '
             'These measurements describe reopen latency on this host. They do not measure '
             'steady-state throughput, write performance or a cold disk cache.</p>'
             '<nav>' + "".join(links) + '</nav><p>Platform ' + html.escape(meta["platform"]) +
             '<br>Binary SHA-256 <code>' + meta["binary_sha256"] + '</code></p></html>')
    (out / "report.html").write_text(page, encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default=os.environ.get("DSADB_BIN", "build/dsadb"))
    parser.add_argument("--rows", nargs="+", type=int, default=[1000, 10000, 100000])
    parser.add_argument("--layout", choices=["dense", "permuted", "both"], default="both")
    parser.add_argument("--changes", type=int, default=16, help="updates in one commit after compaction, 0 for base only")
    parser.add_argument("--repeat", type=int, default=8)
    parser.add_argument("--seed", type=int, default=2023)
    parser.add_argument("--memory-mib", type=int, default=256)
    parser.add_argument("--output", type=Path)
    a = parser.parse_args()
    if min(*a.rows, a.repeat, a.memory_mib) < 1 or not 0 <= a.changes < min(a.rows):
        parser.error("use positive rows, repeat, memory-mib and 0 <= changes < smallest row count")
    out = a.output or Path("bench/results") / datetime.now().strftime("live-index-%Y%m%d-%H%M%S-%f")
    out.mkdir(parents=True, exist_ok=False)
    print(out, flush=True)
    layouts = ["dense", "permuted"] if a.layout == "both" else [a.layout]
    a.changes = [0, a.changes] if a.changes else [0]
    meta = dict(platform=platform.platform(), binary_sha256=hashlib.sha256(Path(a.binary).read_bytes()).hexdigest(),
                revision=os.getenv("DSADB_REVISION"), dsa=os.getenv("DSADB_DSA_REVISION"),
                rows=a.rows, layouts=layouts, seed=a.seed, repeat=a.repeat, changes=a.changes, memory_mib=a.memory_mib,
                workload="Fresh CLI + paged recovery + verified primary-key hit + close. OS cache retained.")
    (out / "manifest.json").write_text(json.dumps(meta, indent=2) + "\n")
    panels = []
    with (out / "samples.jsonl").open("w") as raw, (out / "summary.jsonl").open("w") as summary:
        for layout in layouts:
            results = []
            for n in a.rows:
                with tempfile.TemporaryDirectory() as work:
                    for row in measure(a, n, layout, Path(work) / "live", raw):
                        results.append(row)
                        summary.write(json.dumps(row) + "\n")
                        print(f'{layout:8s} {n:>9,}  {row["changes"]:4} edits  {row["format"]:5s}  '
                              f'{row["elapsed_ms"]:8.3f} ms  peak {row["memory_peak"]:,.0f} B')
            for count in a.changes:
                svg = out / f"{layout}-{count}.svg"
                plot(svg, [v for v in results if v["changes"] == count],
                     f"{count} updates · {layout}", live=True)
                panels.append((layout, count, svg.read_text(encoding="utf-8")))
    write_report(out, meta, panels)
    print("All point answers agree. Report saved to", out / "report.html")


if __name__ == "__main__":
    main()
