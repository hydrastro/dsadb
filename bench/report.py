"""Write an offline index of one benchmark run, including incomplete adapter runs."""
import csv
import json
from html import escape
from pathlib import Path
import sys

root = Path(sys.argv[1])
mode = (root / "mode.txt").read_text().strip()
sections = []


def link(path, label):
    return f'<a href="{escape(path.relative_to(root).as_posix(), quote=True)}">{escape(label)}</a>'


def table(rows):
    lines = []
    for i, row in enumerate(rows):
        tag = "th" if i == 0 else "td"
        lines.append("<tr>" + "".join(f"<{tag}>{escape(x)}</{tag}>" for x in row) + "</tr>")
    return '<div class="scroll"><table>' + "".join(lines) + "</table></div>"


for subdir, title in (("native", "Native embedded reads"),
                      ("adapters", "Durable writes" if mode == "durable" else "SQL adapter reads")):
    folder = root / subdir
    if not folder.is_dir():
        continue
    sections.append(f"<section><h2>{title}</h2>")
    status_file = folder / "status.tsv"
    if status_file.exists():
        for line in status_file.read_text().splitlines():
            engine, status = line.split("\t")
            if status != "ok":
                log = folder / f"{engine}-driver.log"
                sections.append(f"<p><strong>{escape(engine)} failed ({escape(status)}).</strong> "
                                + link(log, "Open driver log") + "</p>")
    engines = [["Engine", "Version", "Interface", "Data rows", "Warm-up", "Measured per repeat"]]
    for path in sorted(folder.glob("*.jsonl")):
        with path.open() as stream:
            first = next((line for line in stream if line.strip()), None)
        if first:
            sample = json.loads(first)
            engines.append([sample["engine"], str(sample["version"]),
                            sample.get("mode", "native prepared cursor"),
                            str(sample.get("rows", sample.get("measured_rows", "see JSONL"))),
                            str(sample.get("warmup", sample.get("warmup_rows", "see harness"))),
                            str(sample.get("samples", sample.get("measured_rows", "")))
                            if subdir != "native" else "varies by workload"])
    if len(engines) > 1:
        sections.append(table(engines))
    charts = {
        "p50.svg": "Median query latency", "comparison.svg": "Median query latency",
        "p95.svg": "p95 query latency", "blocks/throughput.svg": "Point lookup throughput",
        "rows-per-second.svg": "Durable rows per second", "commit-p95.svg": "p95 commit latency",
    }
    for name, label in charts.items():
        path = folder / name
        if path.is_file():
            src = escape(path.relative_to(root).as_posix(), quote=True)
            sections.append(f'<a href="{src}"><img src="{src}" alt="{escape(label)}"></a>')
    summary = folder / "summary.csv"
    if summary.exists():
        with summary.open(newline="") as stream:
            sections.append(table(csv.reader(stream)))
    files = sorted(folder.rglob("*.jsonl"))
    if summary.exists():
        files.insert(0, summary)
    sections.append("<p>" + " · ".join(link(path, path.relative_to(folder).as_posix())
                                       for path in files) + "</p></section>")
host = (root / "host.txt").read_text().strip()
output = f"""<!doctype html>
<html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>DSADB benchmark report</title>
<style>
body{{font:16px/1.5 system-ui,sans-serif;color:#172734;max-width:72rem;margin:2rem auto;padding:0 1rem}}
img{{display:block;max-width:100%;height:auto;margin:1.5rem 0}} .scroll{{overflow-x:auto}}
table{{border-collapse:collapse;font-size:.86rem;font-variant-numeric:tabular-nums}}
th,td{{padding:.42rem .65rem;border-bottom:1px solid #d5dce1;text-align:right}}th:first-child,td:first-child{{text-align:left}}
td:nth-child(2){{overflow-wrap:anywhere;max-width:22rem}}a{{color:#17578b}} section{{margin:2rem 0}} small{{overflow-wrap:anywhere}}
</style><main><h1>DSADB benchmark report</h1><p>{escape(mode)} · {escape(root.name)}</p>
<small>{escape(host)}</small>{''.join(sections)}</main></html>"""
(root / "index.html").write_text(output, encoding="utf-8")
