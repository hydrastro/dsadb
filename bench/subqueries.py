#!/usr/bin/env python3
"""Measure a paged key subquery with and without a primary key."""
import argparse
import html
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
import tempfile


def run(binary, *args):
    process = subprocess.run([binary, *args], text=True, capture_output=True)
    if process.returncode:
        raise SystemExit(f"{binary} failed\n{process.stderr.strip()}")
    return process.stdout.strip()


def report(folder, samples, rows, keys, repeats):
    blocks = []
    labels = list(dict.fromkeys(r["case"] for r in samples))
    for field, title in [("fetch_us", "Fetch time (µs)"), ("page_reads", "Page reads"),
                         ("decoded_rows", "Rows decoded")]:
        medians = [statistics.median(int(r[field]) for r in samples if r["case"] == label)
                   for label in labels]
        blocks.append(f"<h2>{title}</h2>")
        for label, value in zip(labels, medians):
            width = 100 * value / max(1, max(medians))
            blocks.append(f'<section><span>{html.escape(label)}</span><div><i style="width:{width}%"></i>'
                          f'</div><strong>{value:,}</strong></section>')
    versions = "".join(f"<li>{html.escape(r['case'])} · {html.escape(r['version'])}</li>"
                       for r in samples if r["repeat"] == 1)
    (folder / "index.html").write_text(f"""<!doctype html>
<html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>DSADB subquery benchmark</title>
<style>
body{{font:17px/1.5 system-ui;color:#17283a;max-width:760px;margin:5vh auto;padding:0 18px}}
h2{{margin:2em 0 .4em;font-size:1.15rem}}
section{{display:grid;grid-template-columns:8em 1fr 5em;align-items:center;margin:.5em 0}}
div{{background:#eef1f5}}i{{display:block;background:#087f78;height:1.1em}}
strong{{text-align:right;font-variant-numeric:tabular-nums}}a{{color:#075e96}}
</style>
<h1>Finding {keys:,} keys among {rows:,} rows</h1>
<p>Each query returned the expected keys in order. Bars show medians over {repeats}
runs per case after one warmup. Shorter bars indicate less work or time.</p>
{''.join(blocks)}
<h2>How to read these results</h2>
<p>Both tables contain identical rows. Only the indexed table declares a primary key.
Fetch time includes the inner query and output sort. It excludes process startup,
snapshot open, preparation and execution setup. Page reads count pager misses,
including reads served by the operating system cache.</p>
<ul>{versions}</ul><p><a href="samples.jsonl">Raw profiles and SQL</a></p></html>
""", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default=os.environ.get("DSADB_BIN", "build/dsadb"))
    parser.add_argument("--baseline", help="optional older DSADB executable supporting subqueries")
    parser.add_argument("--rows", type=int, default=100000)
    parser.add_argument("--keys", type=int, default=5)
    parser.add_argument("--repeat", type=int, default=11)
    parser.add_argument("--memory-limit", type=int, default=268435456)
    parser.add_argument("--results", type=Path,
                        default=Path(os.environ.get("DSADB_BENCH_RESULTS", "bench/results")))
    args = parser.parse_args()
    if not 1 <= args.keys <= args.rows <= 2147483647 or args.repeat < 1 or args.memory_limit < 1:
        parser.error("require 1 <= keys <= rows <= 2147483647 and positive repeat and memory limit")
    step = args.rows // args.keys
    start = args.rows - (args.keys - 1) * step
    expected = ["k", *map(str, range(start, args.rows + 1, step))]
    cases = [("No key", args.binary, "plain"), ("Primary key", args.binary, "indexed_rows")]
    if args.baseline:
        cases.append(("Old primary key", args.baseline, "indexed_rows"))
    versions = {b: run(b, "--version") for b in dict.fromkeys(b for _, b, _ in cases)}
    args.results.mkdir(parents=True, exist_ok=True)
    folder = Path(tempfile.mkdtemp(prefix="subqueries-", dir=args.results)).resolve()
    samples = []
    memory = ["--memory-limit", str(args.memory_limit)]
    with tempfile.TemporaryDirectory() as work, (folder / "samples.jsonl").open("w") as log:
        snapshot = str(Path(work) / "rows.snap")
        run(args.binary, *memory, "--save", snapshot, "-e", f"""
            CREATE TABLE indexed_rows(k INT PRIMARY KEY, label TEXT);
            INSERT INTO indexed_rows SELECT value, CONCAT('row',CAST(value AS TEXT))
              FROM generate_series(1,{args.rows});
            CREATE TABLE plain AS TABLE indexed_rows;""")
        for repeat in range(args.repeat + 1):
            # Rotate first position to distribute cache and scheduling effects.
            first = repeat % len(cases)
            for label, binary, table in cases[first:] + cases[:first]:
                sql = (f"SELECT k FROM {table} WHERE k IN "
                       f"(SELECT value FROM generate_series({start},{args.rows},{step})) ORDER BY k")
                flags = [*memory, "--paged", "--load", snapshot, "-e"]
                if repeat == 0:
                    if run(binary, *flags, sql).splitlines() != expected:
                        raise SystemExit(f"{label} returned unexpected keys")
                header, values = run(binary, *flags, "EXPLAIN ANALYZE " + sql).splitlines()
                profile = dict(zip(header.split("\t"), values.split("\t"), strict=True))
                if int(profile["actual_rows"]) != args.keys:
                    raise SystemExit(f"{label} returned an unexpected row count")
                if repeat:
                    profile.update(case=label, version=versions[binary], repeat=repeat,
                                   rows=args.rows, keys=args.keys, sql=sql, platform=platform.platform())
                    samples.append(profile)
                    print(json.dumps(profile), file=log, flush=True)
    report(folder, samples, args.rows, args.keys, args.repeat)
    print(folder / "index.html")


if __name__ == "__main__":
    main()
