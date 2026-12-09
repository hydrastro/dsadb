"""Summarize repeats within one interface; input times are per-query microseconds."""
import csv
import json
from collections import defaultdict
from pathlib import Path
from statistics import median
import sys

directory = Path(sys.argv[1])
groups = defaultdict(list)
for path in sorted(directory.glob("*.jsonl")):
    with path.open() as stream:
        for line in stream:
            sample = json.loads(line)
            groups[sample["engine"], sample["workload"]].append(sample)

if len(sys.argv) > 2 and sys.argv[2] == "--durable":
    batches = defaultdict(list)
    for (engine, workload), samples in groups.items():
        if workload != "durable_insert":
            raise ValueError(f"unexpected durable workload {workload}")
        for sample in samples:
            batches[engine, sample["batch_rows"]].append(sample)
    with (directory / "summary.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        fields = [(scope, p) for scope in ("transaction", "commit_ack") for p in (50, 95, 99)]
        writer.writerow(["engine", "batch_rows", "repeats", "measured_commits",
                         "median_rows_per_second", "median_commits_per_second",
                         *(f"median_{scope}_p{p}_us" for scope, p in fields)])
        for (engine, batch), samples in sorted(batches.items()):
            writer.writerow([engine, batch, len(samples), sum(s["committed_transactions"] for s in samples),
                             median(s["rows_per_second"] for s in samples),
                             median(s["commits_per_second"] for s in samples),
                             *(median(s[scope][f"p{p}_us"] for s in samples) for scope, p in fields)])
    sys.exit(0)

with (directory / "summary.csv").open("w", newline="") as stream:
    writer = csv.writer(stream)
    writer.writerow(["engine", "workload", "repeats", "samples", "median_p50_us",
                     "median_p95_us", "median_p99_us", "median_ops_per_query_second"])
    for (engine, workload), samples in sorted(groups.items()):
        metrics = []
        for field in ("p50_us", "p95_us", "p99_us", "ops_per_query_second"):
            values = [sample[field] for sample in samples if field in sample]
            metrics.append(median(values) if values else "")
        writer.writerow([engine, workload, len(samples), sum(s["samples"] for s in samples), *metrics])
