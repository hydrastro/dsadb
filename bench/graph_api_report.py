"""Render a self-contained timings and memory report from graph_api.py JSON."""
from html import escape
import json
from pathlib import Path
import sys

from graph_partition_report import STYLE

LABELS = {
    "weak labels": "Weak component labels",
    "strong sizes": "Strong component sizes",
    "strong count": "Strong component count",
    "strong pairs": "Strong component membership",
    "costs from start": "All reachable costs from one start",
    "costs from one": "Costs for one start and many targets",
    "costs to one": "Costs for many starts and one target",
    "nearest all": "Nearest source for every reachable vertex",
    "nearest selected": "Nearest sources for explicit targets",
    "nearest routes": "Routes from the winning sources",
    "paths from one": "Routes from one start",
    "paths to one": "Routes to one target",
}
EXTRA = """
header{padding-bottom:12px}
h3{margin:14px 0 9px}
.grid{margin-top:12px}
.scale{padding:10px 18px 16px;background:white;border-radius:8px;overflow-x:auto;border:1px solid #dfe7e4}
.scale table{min-width:330px;font-size:.9rem}.scale td,.scale th{padding:7px 6px}
.ok{color:#086351;font-weight:600}.limit{color:#844120}
table{width:100%;border-collapse:collapse;font-size:.81rem;font-variant-numeric:tabular-nums}
th,td{text-align:right;padding:4px 0;border-bottom:1px solid #e8eded}
th:first-child,td:first-child{text-align:left}
.row{grid-template-columns:4.2em 1fr 6em}
.meta{margin:0 0 .45rem}
.ratio{display:inline-block;margin-left:.4em;font-size:1.04rem;color:#153746}
details p{overflow-wrap:anywhere}
@media(max-width:480px){main{padding:18px 4%}section{padding:0 12px 12px}}
"""


def chart(row):
    native, portable = row["native"], row["python"]
    c, py = native["median_ms"], portable["median_ms"]
    scale = max(c, py, 1e-12)
    ratio = f"{py/c:.2f}×" if c else "below timer resolution"
    title = "Contiguous IDs" if row["shape"] == "dense" else "Scattered IDs"
    out = [f'<section><h3>{title}</h3>']
    for name, cls, ms in (("Native", "", c), ("Python", "py", py)):
        out.append(f'<div class="row"><span>{name}</span>'
                   f'<div class="bar {cls}" style="width:{100*ms/scale:.3f}%"></div>'
                   f'<b>{ms:.3f} ms</b></div>')
    out.append(f'<p class="meta">Python time / native time <b class="ratio">{ratio}</b></p>')
    out.append('<table><thead><tr><th>Peak MiB</th><th>DSADB</th><th>Python</th></tr></thead><tbody>')
    for tag, values in (("Native", native), ("Python", portable)):
        out.append(f'<tr><td>{tag} backend</td><td>{values["db_peak_bytes"]/2**20:.3f}</td>'
                   f'<td>{values["python_peak_bytes"]/2**20:.3f}</td></tr>')
    out.append('</tbody></table><details><summary>Individual samples in ms</summary>')
    for tag, values in (("Native", native), ("Python", portable)):
        samples = ", ".join(f"{n:.3f}" for n in values["samples_ms"])
        out.append(f'<p>{tag} <code>{samples}</code></p>')
    out.append('</details></section>')
    return "".join(out)


def shared_search(data):
    meta = data["metadata"]
    out = [f"""<article id="shared"><h2>One search or one per source?</h2>
<p>Both methods use native DSADB on a separate fixture with {meta['vertices']:,} scattered IDs
and {meta['edges']:,} edges. One <code>nearest_sources</code> call competes with one
<code>costs_from</code> call per source followed by a Python merge. Both return the same
sorted vertex, source and cost triples. Every winner here is unique by cost.</p>
<div class="scale"><table><thead><tr><th>Sources</th><th>Shared</th><th>Repeated</th>
<th>Repeated / shared</th></tr></thead><tbody>"""]
    for r in data["results"]:
        out.append(f'<tr><td>{r["sources"]}</td><td>{r["shared"]["median_ms"]:.2f} ms</td>'
                   f'<td>{r["repeated"]["median_ms"]:.2f} ms</td><td><b>{r["speedup"]:.2f}×</b></td></tr>')
    out.append(f'</tbody></table><p class="meta">Median of {meta["repeat"]} timed calls per method. '
               'A ratio above 1 favors a shared search.</p><details><summary>Individual samples in ms</summary>')
    for r in data["results"]:
        for key in ("shared", "repeated"):
            times = ", ".join(f"{n:.3f}" for n in r[key]["samples_ms"])
            out.append(f'<p>{r["sources"]} · {key} <code>{times}</code></p>')
    budgets = data["budgets"]
    out.append(f"""</details></div><h3>Database memory limits</h3>
<p>Each query requested {budgets[0]['requests']:,} answers, five copies of every target.
The pair query uses one start and the assignment query uses 64 sources.
Each cell uses a fresh reader. Green means every answer matched. A limit means DSADB
stopped the query. A subsequent SQL statement succeeded on every reader.</p>
<div class="scale"><table><thead><tr><th>Budget</th><th>Pair costs</th>
<th>Nearest sources</th></tr></thead><tbody>""")
    for limit in sorted({r["memory_kib"] for r in budgets}):
        out.append(f'<tr><td>{limit:,} KiB</td>')
        for name in ("minimum_costs", "nearest_sources"):
            row, = [r for r in budgets if r["memory_kib"] == limit and r["case"] == name]
            state = "ok" if row["status"] == "ok" else "limit"
            out.append(f'<td class="{state}">{state} · {row["db_peak_bytes"]/1024:,.0f} KiB</td>')
        out.append('</tr>')
    out.append('</tbody></table><p class="meta">Cells include peak tracked database memory. '
               'Python inputs and result objects are outside this budget.</p></div></article>')
    return "".join(out)


def render(data, nearest=None):
    meta, rows = data["metadata"], data["results"]
    if nearest and nearest["metadata"]["module_sha256"] != meta["module_sha256"]:
        raise ValueError("use measurements from the same graph extension")
    nav = '<a href="#shared">Shared search</a>' if nearest else ''
    if any("sources" in r for r in rows):
        nav += '<a href="#nearest">Nearest sources</a>'
    out = [f"""<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DSADB · Graph API benchmark</title><style>{STYLE}{EXTRA}</style></head>
<body><main><header><small>DSADB / Graph analytics</small><h1>Graph queries from Python</h1>
<p>{meta['vertices']:,} vertices · {rows[0]['edges']:,} weighted edges · {meta['repeat']} timed calls
per backend and case · {meta['memory_mib']} MiB database budget per reader</p>
<p>Each pair compares the same Python helper on the same indexed snapshot.
Median time includes SQL, graph construction, the search and Python result objects.
Shorter bars are faster. Each pair has its own scale.</p>
<nav>{nav}<a href="#components">Components</a><a href="#costs">Costs</a>
<a href="#paths">Routes</a><a href="#method">Method and limits</a></nav></header>"""]
    if nearest:
        out.append(shared_search(nearest))
    anchors = {"weak labels": "components", "costs from start": "costs", "paths from one": "paths", "nearest all": "nearest"}
    for case, title in LABELS.items():
        group = [r for r in rows if r["case"] == case]
        if not group:
            continue
        anchor = f' id="{anchors[case]}"' if case in anchors else ""
        count = group[0]["requests"]
        hint = f'<div class="meta">{count:,} input pairs per call</div>' if count > 1 else ""
        if "sources" in group[0]:
            targets = f"{count:,} targets" if count else "all reachable vertices"
            hint = f'<div class="meta">{group[0]["sources"]:,} sources · {targets}</div>'
        out.append(f'<article{anchor}><h2>{title}</h2>{hint}<div class="grid">')
        out.extend(chart(r) for r in group)
        out.append('</div></article>')
    out.append(f"""<footer id="method"><h2>Method and limits</h2>
<p>The main comparison uses a directed chain, reverse edges within groups of 16 and equal-cost shortcuts
of 16 steps. Only the vertex IDs change. The graph-enabled module runs both backends.
Every measured result matched the portable implementation. Component labels, sizes,
membership and costs also matched the graph’s known answers.</p>
<p>Each reader warms up once. Backend order alternates. Opening the snapshot, fixture
generation, output checks and result cleanup fall outside the timer. These local runs
measure single-reader workloads on two fixtures. They do not measure throughput under load.</p>
<p>The DSADB column includes the connection and graph workspace. The Python column uses
tracemalloc in a separate untimed call. Peaks occur at different times and exclude some
process allocations. Adding them would misstate process memory.</p>
<p>Python {escape(meta['python'])} · {escape(meta['platform'])}</p>
<details><summary>Extension SHA-256</summary><code>{escape(meta['module_sha256'])}</code></details>
</footer></main></body></html>""")
    return "".join(out)


if __name__ == "__main__":
    if len(sys.argv) not in (2, 3):
        raise SystemExit("usage: python3 bench/graph_api_report.py results.json [nearest.json] > results.html")
    print(render(*(json.loads(Path(arg).read_text(encoding="utf-8")) for arg in sys.argv[1:])))
