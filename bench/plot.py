#!/usr/bin/env python3
import json
import statistics
import sys
from pathlib import Path
from xml.sax.saxutils import escape

if len(sys.argv) < 3:
    raise SystemExit("usage: python3 bench/plot.py output.svg results.jsonl [...]")

metric = "p95_us" if "--p95" in sys.argv else "p50_us"
if "--p95" in sys.argv: sys.argv.remove("--p95")
groups = {}
for filename in sys.argv[2:]:
    for line in Path(filename).read_text().splitlines():
        if line.strip():
            row = json.loads(line)
            groups.setdefault((row["workload"], row["engine"]), []).append(row[metric])

workloads = list(dict.fromkeys(workload for workload, _ in groups))
engines = sorted({engine for _, engine in groups})
colors = ["#2563eb", "#e05a35", "#27846a", "#8b5cf6"]
width = 900
height = 110 + 105 * len(workloads)
parts = [
    f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
    f'viewBox="0 0 {width} {height}">',
    '<rect width="100%" height="100%" fill="white"/>',
    '<text x="24" y="34" font-family="sans-serif" font-size="20">'
    f'Median {metric[:3]} query latency across repeats (µs, logarithmic scale)</text>',
]
import math
maximum = max(statistics.median(values) for values in groups.values())
scale = math.log10(maximum + 1)

for index, workload in enumerate(workloads):
    top = 70 + index * 105
    parts.append(
        f'<text x="24" y="{top + 16}" font-family="sans-serif" '
        f'font-size="16">{escape(workload)}</text>'
    )
    for position, engine in enumerate(engines):
        values = groups.get((workload, engine))
        if not values:
            continue
        latency = statistics.median(values)
        y = top + 24 + position * 19
        bar = 580 * math.log10(latency + 1) / scale
        color = colors[position % len(colors)]
        parts.append(
            f'<rect x="150" y="{y}" width="{bar:.1f}" height="13" fill="{color}"/>'
            f'<text x="75" y="{y + 11}" font-family="sans-serif" font-size="11" '
            f'fill="black">{escape(engine)}</text>'
            f'<text x="{160 + bar:.1f}" y="{y + 11}" font-family="sans-serif" '
            f'font-size="12">{latency:.1f} µs</text>'
        )
parts.append("</svg>")
Path(sys.argv[1]).write_text("\n".join(parts))
