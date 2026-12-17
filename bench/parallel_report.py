#!/usr/bin/env python3
"""Build an offline scaling report from one fixed-work parallel benchmark run."""
import argparse
from collections import defaultdict
import csv
from html import escape
import json
from pathlib import Path
from statistics import median


COLORS = {"dsadb": "#17655a", "dsadb-tcp": "#008784", "sqlite": "#2c60a4", "postgres": "#ad5023", "mariadb": "#704797"}


def summarize(records):
    groups = defaultdict(list)
    for row in records:
        groups[row["workload"], row["engine"], row["workers"]].append(row)
    summary = []
    for (workload, engine, workers), group in sorted(groups.items()):
        row = dict(workload=workload, engine=engine, workers=workers, repeats=len(group))
        for metric in ("ops_s", "p50_us", "p95_us", "p99_us"):
            row[metric] = median(sample[metric] for sample in group)
        baseline = groups.get((workload, engine, 1))
        row["speedup"] = row["ops_s"] / median(s["ops_s"] for s in baseline) if baseline else None
        summary.append(row)
    return summary


def chart(rows, metric, title):
    workers = sorted({row["workers"] for row in rows})
    ceiling = max(row[metric] for row in rows) or 1
    def x(count):
        return 279 if len(workers) == 1 else 68 + 422 * (count-workers[0]) / (workers[-1]-workers[0])
    def y(value):
        return 185 - 151 * value / ceiling

    parts = [f'<svg viewBox="0 0 510 230" role="img" aria-label="{escape(title)}">',
             f'<title>{escape(title)}</title><text x="68" y="19">{escape(title)}</text>']
    for tick in range(5):
        value = ceiling * tick / 4
        pos = y(value)
        parts.append(f'<path d="M68 {pos:.1f} H490" stroke="#d6e0e0"/>'
                     f'<text x="62" y="{pos+4:.1f}" text-anchor="end">{value:,.3g}</text>')
    ticks = workers
    if len(workers) > 7:
        ticks = [workers[round(i * (len(workers)-1)/6)] for i in range(7)]
    for tick in ticks:
        parts.append(f'<text x="{x(tick):.1f}" y="202" text-anchor="middle">{tick}</text>')
    parts.append('<text x="279" y="222" text-anchor="middle">Workers</text>')
    for engine in sorted({row["engine"] for row in rows}):
        points = sorted((row["workers"], row[metric]) for row in rows if row["engine"] == engine)
        color = COLORS.get(engine, "#485159")
        coords = " ".join(f"{x(w):.1f},{y(v):.1f}" for w, v in points)
        parts.append(f'<polyline points="{coords}" fill="none" stroke="{color}" stroke-width="2.5"/>')
        for w, v in points:
            parts.append(f'<circle cx="{x(w):.1f}" cy="{y(v):.1f}" r="4" fill="{color}">'
                         f'<title>{escape(engine)}, {w} workers: {v:,.2f}</title></circle>')
    return "".join(parts) + "</svg>"


def write_report(folder, complete):
    records = [json.loads(line) for line in (folder / "runs.jsonl").read_text().splitlines() if line.strip()]
    summary = summarize(records)
    parts = ['<!doctype html><html lang="en"><meta charset="utf-8">',
             '<meta name="viewport" content="width=device-width, initial-scale=1"><title>Parallel benchmark</title>',
             '<style>body{font:16px/1.5 system-ui;color:#172d32;max-width:1100px;margin:2rem auto;padding:0 1rem}'
             'svg{width:100%;height:auto;font:12px system-ui;fill:#253d42}.charts{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,360px),1fr))}'
             'table{border-collapse:collapse;font-variant-numeric:tabular-nums}td,th{padding:.35rem .7rem;text-align:right;border-bottom:1px solid #d6e0e0}'
             'td:first-child,th:first-child{text-align:left}.scroll{overflow:auto}section{margin:2rem 0}a{color:#145c70}</style>',
             '<h1>Parallel benchmark</h1>']
    if not complete:
        parts.append('<p>Partial run. Only completed measurements appear below.</p>')
    parts.append('<p><a href="runs.jsonl">Raw runs</a> · <a href="run.json">Configuration</a>')
    if summary:
        with (folder / "scaling.csv").open("w", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=summary[0])
            writer.writeheader()
            writer.writerows(summary)
        parts.append(' · <a href="scaling.csv">Scaling CSV</a></p>')
        parts.append(f'<p>{records[0]["rows"]:,} rows · {records[0]["operations"]:,} operations per repeat. '
                     'Lines show medians across repeats. Speedup compares throughput with one worker on the same engine.</p>')
    else:
        parts.append('</p><p>No completed measurements.</p>')
    config = json.loads((folder / "run.json").read_text())["arguments"]
    if ("dsadb" in config["engines"] and any(w > 1 for w in config["workers"])
            and set(config["workloads"]) & {"hot_update", "rollback", "mixed"}):
        parts.append("<p>DSADB live writes use one worker. Higher worker counts are skipped for its write workloads.</p>")
    for workload in sorted({row["workload"] for row in summary}):
        rows = [row for row in summary if row["workload"] == workload]
        engines = sorted({row["engine"] for row in rows})
        legend = " · ".join(f'<b style="color:{COLORS.get(e, "#485159")}">{escape(e)}</b>' for e in engines)
        parts.extend([f'<section><h2>{escape(workload)}</h2><p>{legend}</p><div class="charts">',
                      chart(rows, "ops_s", "Throughput (operations/s)"), chart(rows, "p95_us", "p95 latency (µs)"),
                      '</div><div class="scroll"><table><tr><th>Engine</th><th>Workers</th><th>Repeats</th>'
                      '<th>Ops/s</th><th>p95 (µs)</th><th>p99 (µs)</th><th>Speedup</th></tr>'])
        for row in rows:
            ratio = row["speedup"]
            cells = (escape(row["engine"]), row["workers"], row["repeats"], f'{row["ops_s"]:,.1f}',
                     f'{row["p95_us"]:,.2f}', f'{row["p99_us"]:,.2f}', '—' if ratio is None else f'{ratio:.2f}×')
            parts.append("<tr>" + "".join(f"<td>{v}</td>" for v in cells) + "</tr>")
        parts.append("</table></div></section>")
    (folder / "index.html").write_text("\n".join(parts) + "</html>", encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    folder = parser.parse_args().folder
    write_report(folder, (folder / "COMPLETE").exists())
