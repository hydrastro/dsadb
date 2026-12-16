"""Offline comparison of native, Python and repeated single-failure queries."""
from html import escape
import json
from pathlib import Path
import sys

from graph_partition_report import STYLE

METHODS = (("native", "Native", ""), ("python", "Python", "py"), ("independent", "Separate", "sep"))
DIRECTIONS = {"out": "From sources", "in": "Toward sources", "either": "Two-way travel"}
EXTRA = """
.grid{grid-template-columns:repeat(3,minmax(0,1fr));gap:14px}
.lead{padding:18px 22px;border-radius:8px;background:#dff1ea;margin:20px 0}
.lead strong{display:block;color:#094b46;font-size:1.55rem;font-variant-numeric:tabular-nums}
section{min-width:0;break-inside:avoid}
.row{grid-template-columns:4.7em 1fr 6em}
.sep{background:#a35020}
table{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums;font-size:.81rem}
th,td{text-align:right;padding:6px 0;border-bottom:1px solid #e8eded}
th:first-child,td:first-child{text-align:left}
details p{overflow-wrap:anywhere}
@media(max-width:980px){.grid{grid-template-columns:repeat(auto-fit,minmax(min(320px,100%),1fr))}}
@media(max-width:480px){main{padding:16px 3%}section{padding:0 12px 12px}.lead{padding:14px}}
"""


def panel(row):
    elements = [f'<section><h3>{DIRECTIONS[row["direction"]]}</h3>',
                f'<p class="meta">{row["assigned"]:,d} served · {row["protected"]:,d} with backup</p>']
    scale = max(row[key]["median_ms"] for key, _, _ in METHODS)
    for key, name, style in METHODS:
        ms = row[key]["median_ms"]
        elements.append(f'<div class="row"><span>{name}</span>'
                        f'<div class="bar {style}" style="width:{100 * ms / scale:.3f}%"></div>'
                        f'<b>{ms:.2f} ms</b></div>')
    elements.append(f'<p class="meta">Python / native <b>{row["python_over_native"]:.2f}×</b><br>'
                    f'Separate / native <b>{row["independent_over_native"]:.2f}×</b></p>'
                    '<details><summary>Timings and memory</summary><table><thead>'
                    '<tr><th>Peak MiB</th><th>Database</th><th>Python</th></tr></thead><tbody>')
    for key, name, _ in METHODS:
        elements.append(f'<tr><td>{name}</td><td>{row[key]["db_peak_bytes"]/2**20:.3f}</td>'
                        f'<td>{row[key]["python_peak_bytes"]/2**20:.3f}</td></tr>')
    elements.append('</tbody></table><p>Individual samples in milliseconds</p>')
    for key, name, _ in METHODS:
        samples = ", ".join(f"{n:.3f}" for n in row[key]["samples_ms"])
        elements.append(f'<p>{name} <code>{samples}</code></p>')
    return "".join(elements) + "</details></section>"


def render(data):
    meta, rows = data["metadata"], data["results"]
    vertices, roads = len(meta["candidate_vertices"]), len(meta["candidate_edges"])
    focus, = [r for r in rows if r["stride"] == 1 and r["direction"] == "out"]
    parts = [f"""<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DSADB · Independent closure timings</title><style>{STYLE}{EXTRA}</style></head>
<body><main><header><small>DSADB / Graph analytics</small><h1>Ranking independent closures</h1>
<p>{meta['vertices']:,d} vertices · {meta['edges']:,d} weighted roads · {focus['sources']:,d} sources ·
{meta['repeat']:,d} timed runs per method and case</p>
<div class="lead"><strong>{focus['native']['median_ms']:.2f} ms to rank {vertices + roads} closures</strong>
For outward travel to all {focus['targets']:,d} targets, the Python median was
{focus['python']['median_ms']:.2f} ms. Separate native comparisons took
{focus['independent']['median_ms']:.2f} ms.</div>
<p>Each run closes {vertices} vertices and {roads} roads one at a time.
Native and Python each read the graph once. Separate calls use the native
<code>graph_impact</code> helper once per candidate, including its full service breakdown.
All three methods returned identical rankings.</p>
<p class="meta">Bars show median elapsed time. Shorter is faster. Each panel uses its own scale.</p></header>"""]
    for stride, title in ((1, "Every vertex"), (32, "Every 32nd vertex")):
        subset = [r for r in rows if r["stride"] == stride]
        parts.append(f'<article><h2>{title} · {subset[0]["targets"]:,d} requests</h2><div class="grid">')
        parts.extend(panel(row) for row in subset)
        parts.append('</div></article>')
    parts.append(f"""<footer><h2>Measurement conditions</h2>
<p>The indexed snapshot contains a chain, reverse edges within 16-vertex groups and 16-step
shortcuts of equal cost. Vertex IDs are scattered. Sources occur every 64 vertices.
Travel can follow stored edges, reverse them or use both directions.</p>
<p>Each method used its own warmed connection with a {meta['memory_mib']:,d} MiB database budget.
Timing order rotated. Samples include SQL, routing, Python objects and sorting. Each output
was compared with the separate calls outside the timed interval. These are local results on
this workload. Database peaks include the connection. Python peaks were measured in a separate
untimed call with <code>tracemalloc</code>. The peaks can occur at different times.</p>
<p>Python {escape(meta['python'])} · {escape(meta['platform'])}</p>
<details><summary>Extension SHA-256</summary><code>{escape(meta['module_sha256'])}</code></details>
</footer></main></body></html>""")
    return "".join(parts)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: python3 bench/graph_risk_report.py results.json > results.html")
    print(render(json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))))
