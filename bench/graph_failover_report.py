"""Render a self-contained HTML report from the two-source benchmark."""
from html import escape
import json
from pathlib import Path
import sys

from graph_partition_report import STYLE

EXTRA = """
header{padding-bottom:10px}
.row{grid-template-columns:6.8em 1fr 6em}
table{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums;font-size:.86rem}
th,td{text-align:right;padding:6px 0;border-bottom:1px solid #e8eded}
th:first-child,td:first-child{text-align:left}
.rerun{background:#a35020}
.lead{padding:18px;background:#def1e9;border-radius:8px;margin:18px 0 24px}
.lead strong{display:block;color:#094b46;font-size:1.55rem;font-variant-numeric:tabular-nums}
.meta{margin-top:.4em;font-size:.88rem}
article{break-inside:auto}section{break-inside:avoid}
details p{overflow-wrap:anywhere}nav{gap:1em}
@media(max-width:480px){main{padding:16px 3%}.row{font-size:.77rem}section{padding:0 10px 12px}}
"""
METHODS = (("native", "Native", ""), ("python", "Python", "py"), ("recompute", "Rerun", "rerun"))


def card(row):
    direction = {"either": "Two-way", "out": "One-way"}[row["direction"]]
    out = [f'<section><h3>{direction} · {row["sources"]:,} sources</h3>',
           f'<p class="meta">{row["protected"]:,} of {row["targets"]:,} targets have a backup. '
           f'The rerun method made {row["repeated_reads"]:,} queries.</p>']
    scale = max(row[key]["median_ms"] for key, _, _ in METHODS)
    for key, name, style in METHODS:
        ms = row[key]["median_ms"]
        out.append(f'<div class="row"><span>{name}</span>'
                   f'<div class="bar {style}" style="width:{100*ms/scale:.3f}%"></div>'
                   f'<b>{ms:.2f} ms</b></div>')
    out.append(f'<p>Rerun time / native time <b>{row["speedup"]:.2f}×</b></p>')
    out.append('<table><thead><tr><th>Peak MiB</th><th>Database</th><th>Python</th></tr></thead><tbody>')
    for key, name, _ in METHODS:
        record = row[key]
        out.append(f'<tr><td>{name}</td><td>{record["db_peak_bytes"]/2**20:.3f}</td>'
                   f'<td>{record["python_peak_bytes"]/2**20:.3f}</td></tr>')
    out.append('</tbody></table><details><summary>Individual samples in ms</summary>')
    for key, name, _ in METHODS:
        values = ", ".join(f"{n:.3f}" for n in row[key]["samples_ms"])
        out.append(f'<p>{name} <code>{values}</code></p>')
    out.append('</details></section>')
    return "".join(out)


def render(data):
    meta, rows = data["metadata"], data["results"]
    focus, = [r for r in rows if r["sources"] == 64 and r["direction"] == "either" and not r["paths"]]
    out = [f"""<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DSADB · Backup source benchmark</title><style>{STYLE}{EXTRA}</style></head>
<body><main><header><small>DSADB / Graph analytics</small><h1>Finding the next closest source</h1>
<p>{meta['vertices']:,} vertices · {meta['edges']:,} weighted edges · {meta['repeat']:,} timed calls
per method and case · {meta['memory_mib']:,} MiB per database reader</p>
<div class="lead"><strong>{focus['native']['median_ms']:.2f} ms for a primary and a backup at every vertex</strong>
The 64-source two-way case took {focus['recompute']['median_ms']:.2f} ms with targeted reruns.
Both approaches produced the same {focus['targets']:,} pairs. These are local medians.</div>
<p><b>Native</b> and <b>Python</b> each use one search. <b>Rerun</b> uses the original native
helper and recomputes only the affected targets after excluding each winning source.
All three include the time to read the graph and construct Python results.</p>
<nav><a href="#labels">Labels</a><a href="#routes">Full routes</a><a href="#method">How to read the results</a></nav>
<p class="meta">Shorter bars indicate faster calls. Each panel has its own time scale.</p></header>"""]
    for routes, anchor, title in ((False, "labels", "Source, cost and hops for every vertex"),
                                  (True, "routes", "Full routes to selected targets")):
        out.append(f'<article id="{anchor}"><h2>{title}</h2><div class="grid">')
        out.extend(card(row) for row in rows if row["paths"] == routes)
        out.append('</div></article>')
    out.append(f"""<footer id="method"><h2>How to read the results</h2>
<p>Each source outage affects service only. Roads and transit vertices stay open.
Two-way traversal can follow any road in reverse. One-way traversal follows the stored
directions. The graph uses a forward chain, reverse links inside groups of 16 and
equal-cost shortcuts of 16 steps. IDs are scattered and signed. Sources are evenly spaced.
The route sample takes one target a quarter of the way through each source interval.</p>
<p>The fixture gives known winning costs and hop counts. All methods agreed on both labels
and complete alternating route IDs. Every method used a separate reader on the same indexed
snapshot, warmed up once and rotated timing order. The ratios compare medians of entire
calls including repeated graph reads. They describe this snapshot and workload.</p>
<p>The database peak includes the connection and working arrays. Python peaks were measured
with tracemalloc in separate untimed runs. These peaks can occur at different times,
so their sum would misstate process memory.</p>
<p>Python {escape(meta['python'])} · {escape(meta['platform'])}</p>
<details><summary>Extension SHA-256</summary><code>{escape(meta['module_sha256'])}</code></details>
</footer></main></body></html>""")
    return "".join(out)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: python3 bench/graph_failover_report.py results.json > results.html")
    print(render(json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))))
