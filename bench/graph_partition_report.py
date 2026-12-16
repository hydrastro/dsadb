"""Generate offline component charts, including the underlying timed samples."""
from html import escape
import json
from pathlib import Path
import sys


NAMES = {"chain": "Chain", "star": "Star", "isolates": "Isolated vertices",
         "ring": "Ring · consecutive IDs", "sparse": "Ring · scattered IDs",
         "clusters": "One-way clusters", "cliques": "Two-way cliques"}

STYLE = """
*{box-sizing:border-box}body{margin:0;background:#f7f8f6;color:#122e39;font:16px/1.6 system-ui,sans-serif}
main{max-width:1060px;margin:auto;padding:40px 5%}header{border-top:5px solid #09645f}
small,h3{font-size:.77rem;letter-spacing:.11em;text-transform:uppercase;font-weight:700;color:#09645f}
small{display:block;margin:18px 0}h1,h2,h3,p{margin:0 0 .6rem}h1{font-size:clamp(2rem,4vw,3rem);line-height:1.15;letter-spacing:-.04em}
h2{font-size:1.3rem;letter-spacing:-.02em}h3{margin-top:16px}a{color:#09645f}
p{max-width:82ch}header p,footer{color:#465f69}nav{display:flex;flex-wrap:wrap;gap:1.2em;margin:20px 0}
article{border-top:1px solid #ccd7d3;padding:22px 0;break-inside:avoid}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(345px,100%),1fr));gap:10px 24px}
section{background:white;border:1px solid #dfe7e4;padding:0 18px 14px;border-radius:8px}
.row{display:grid;align-items:center;grid-template-columns:4em 1fr 6em;gap:.45rem;margin:6px 0;font-size:.875rem}
b{font-variant-numeric:tabular-nums;text-align:right}.bar{height:13px;border-radius:3px;background:#037867}
.py{background:#5655a8}.meta{font-size:.87rem;color:#425b67}summary{cursor:pointer;color:#09645f}
details{margin-top:.65em;font-size:.83rem}code{overflow-wrap:anywhere}footer{margin-top:20px;border-top:1px solid #ccd7d3;padding-top:20px}
@media print{body{background:white}main{padding:0}nav{display:none}.bar{print-color-adjust:exact}article{padding:8px 0}}
"""


def chart(row):
    native, python = row["native"], row["python"]
    times = (native["median_ms"], python["median_ms"])
    ratio = f"{times[1]/times[0]:.2f}×" if times[0] else "below timer resolution"
    title = "Weak" if row["mode"] == "weak" else "Strong"
    parts = [f'<section><h3>{title} components</h3>']
    scale = max(*times, 1e-12)
    for name, cls, ms in zip(("C / DSA", "Python"), ("", "py"), times):
        parts.append(f'<div class="row"><span>{name}</span><div class="bar {cls}" '
                     f'style="width:{100*ms/scale:.3f}%"></div><b>{ms:.3f} ms</b></div>')
    parts.append(f'<p class="meta">{row["components"]:,} groups · Python time / C time <b>{ratio}</b></p>')
    parts.append('<details><summary>Samples and memory</summary>')
    for name, values in (("C", native), ("Python", python)):
        samples = ", ".join(f"{n:.3f}" for n in values["samples_ms"])
        parts.append(f"<p>{name} (ms) <code>{samples}</code></p>")
    parts.append(f'<p>Peak DSADB allocation in C {native["db_peak_bytes"]:,} bytes</p></details></section>')
    return "".join(parts)


def render(data):
    meta = data["metadata"]
    rows = data["results"]
    out = [f"""<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DSADB · Component timings</title><style>{STYLE}</style>
<main><header><small>DSADB / Graph analytics</small><h1>Component timings</h1>
<p>{meta['vertices']:,} vertices per graph · {meta['repeat']} timed runs after one warm-up
· {meta['memory_mib']} MiB DSADB budget per reader</p>
<p>Median time from query execution to complete labels. Shorter bars are faster.
Each pair has its own scale. Select a chart’s sample list for individual timings.</p>
<nav>"""]
    shapes = list(dict.fromkeys(r["shape"] for r in rows))
    for shape in shapes:
        out.append(f'<a href="#{escape(shape)}">{escape(NAMES[shape])}</a>')
    out.append("</nav></header>")
    for shape in shapes:
        pair = [r for r in rows if r["shape"] == shape]
        out.append(f'<article id="{escape(shape)}"><h2>{escape(NAMES[shape])}</h2>'
                   f'<div class="meta">{pair[0]["edges"]:,} directed edges</div><div class="grid">')
        out.extend(chart(r) for r in pair)
        out.append("</div></article>")
    out.append(f"""<footer><h2>How to read these measurements</h2>
<p>Each implementation reads the same indexed DSADB snapshot. C uses a prepared
query and returns native rows. Python executes through the extension and produces
Python objects. Both include projection, graph construction, traversal and label
generation. Loading the fixture, opening the reader, result checks, C output
serialization and process startup are outside the timer.</p>
<p>Every sample was checked against the expected labels. Native peak allocation
includes the connection. Python heap usage is outside the database budget.
These are local, single-reader workloads. The ratios describe these two call paths.</p>
<p>Cluster size up to {meta['cluster_size']} · Python {escape(meta['python'])}
· {escape(meta['platform'])}</p>
<details><summary>Build fingerprints</summary>
<p>C runner SHA-256 <code>{escape(meta['native_sha256'])}</code></p>
<p>Extension SHA-256 <code>{escape(meta['dsadb_module_sha256'])}</code></p></details>
</footer></main></html>""")
    return "".join(out)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: python3 bench/graph_partition_report.py results.json > results.html")
    print(render(json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))))
