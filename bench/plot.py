#!/usr/bin/env python3
"""Plot per-engine medians of repeated benchmark measurements."""
import argparse
import json
import math
from collections import defaultdict
from pathlib import Path
from statistics import median
from xml.sax.saxutils import escape

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("output", type=Path)
parser.add_argument("samples", type=Path, nargs="+")
parser.add_argument("--by-file", action="store_true", help="include the input filename stem in each series label")
metrics = parser.add_mutually_exclusive_group()
metrics.add_argument("--p95", action="store_true")
metrics.add_argument("--throughput", action="store_true")
metrics.add_argument("--durable-rate", action="store_true")
metrics.add_argument("--commit-p95", action="store_true")
args = parser.parse_args()
rate = args.durable_rate or args.throughput
durable = args.durable_rate or args.commit_p95
groups = defaultdict(list)
for filename in args.samples:
    with filename.open() as stream:
        for line in stream:
            if not line.strip():
                continue
            row = json.loads(line)
            engine = row["engine"]
            if args.by_file:
                engine += " " + filename.stem
            category = row["batch_rows"] if durable else row["workload"]
            if args.throughput:
                engine += " " + row["interface"]
                value = row["ops_per_second"]
            elif args.durable_rate:
                value = row["rows_per_second"]
            elif args.commit_p95:
                value = row["commit_ack"]["p95_us"]
            else:
                value = row["p95_us" if args.p95 else "p50_us"]
            if not math.isfinite(value) or value < 0:
                parser.error(f"invalid measurement in {filename}")
            groups[category, engine].append(value)
if not groups:
    parser.error("no benchmark samples")

categories = list(dict.fromkeys(category for category, _ in groups))
if durable:
    categories.sort()
engines = sorted({engine for _, engine in groups})
colors = ["#2563eb", "#b74728", "#287559", "#7546a0"]
stride = 44 + 21 * len(engines)
height = 70 + stride * len(categories)
title = ("Native point throughput (lookups/s)" if args.throughput else
         "Durable insert throughput (rows/s)" if args.durable_rate else
         "p95 commit acknowledgement latency (µs)" if args.commit_p95 else
         f"p{95 if args.p95 else 50} query latency (µs)")
subtitle = "Median across repeats · " + ("linear scale" if rate else "log(1 + latency) scale")
parts = [
    f'<svg xmlns="http://www.w3.org/2000/svg" width="900" height="{height}" viewBox="0 0 900 {height}">',
    f'<title>{escape(title)}</title><rect width="100%" height="100%" fill="white"/>',
    '<g font-family="sans-serif" fill="#192735">',
    f'<text x="24" y="28" font-size="19">{escape(title)}</text>',
    f'<text x="24" y="49" font-size="13">{escape(subtitle)}</text>',
]
maximum = max(median(values) for values in groups.values())
scale = maximum if rate else math.log1p(maximum)
for index, category in enumerate(categories):
    top = 70 + index * stride
    label = f"{category} rows per transaction" if durable else category
    parts.append(f'<text x="24" y="{top + 14}" font-size="15">{escape(label)}</text>')
    for pos, engine in enumerate(engines):
        values = groups.get((category, engine))
        if not values:
            continue
        value = median(values)
        bar = 540 * (value if rate else math.log1p(value)) / scale if scale else 0
        y = top + 23 + pos * 21
        unit = f"{value:,.0f}" if rate else f"{value:,.2f} µs"
        parts.extend([
            f'<text x="34" y="{y + 11}" font-size="12">{escape(engine)}</text>',
            f'<rect x="174" y="{y}" width="{bar:.2f}" height="13" fill="{colors[pos % len(colors)]}"/>',
            f'<text x="{184 + bar:.2f}" y="{y + 11}" font-size="12">{unit}</text>',
        ])
parts.append("</g></svg>")
args.output.write_text("\n".join(parts), encoding="utf-8")
