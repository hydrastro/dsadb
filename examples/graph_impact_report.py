"""Offline aggregate before-and-after report for a graph closure scenario."""
from html import escape


STYLE = """
*{box-sizing:border-box}
:root{--ink:#172e3b;--muted:#48616b;--rule:#d8e2e2;--teal:#00745b;--orange:#a24120}
body{margin:0;color:var(--ink);background:#f2f5f4;font:16px/1.5 system-ui,sans-serif;font-variant-numeric:tabular-nums}
header{background:#102f39;color:white;border-bottom:5px solid #68d5ac}
main,header>div{max-width:1080px;padding:26px 36px;margin:auto}
h1,h2,h3,p,dl,dd{margin:0}
h1{font-size:clamp(2rem,4vw,2.7rem);line-height:1.13;letter-spacing:-.04em;margin:19px 0 10px}
h2{font-size:1.2rem;letter-spacing:-.02em;margin-bottom:8px}
header p{max-width:78ch;color:#dbe9e8}
.brand,.heading,.key{display:flex;gap:12px;align-items:center;justify-content:space-between;flex-wrap:wrap}
.brand,h3{font-size:.77rem;letter-spacing:.1em;text-transform:uppercase;font-weight:700;color:#9beaca}
h3{color:var(--teal);margin:0 0 8px}
.note,dt,.key,footer{font-size:.88rem;color:var(--muted)}
main{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:16px}
section{padding:21px 24px;border:1px solid var(--rule);border-radius:11px;background:white;min-width:0}
.wide,footer{grid-column:1/-1}
.metrics{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));margin:16px 0 21px}
.metrics div{padding:0 16px;border-left:1px solid var(--rule)}
.metrics div:first-child{padding-left:0;border-left:0}
dd{font-weight:730;font-size:1.95rem;letter-spacing:-.035em;overflow-wrap:anywhere}
.green{color:var(--teal)}.lost{color:var(--orange)}
.track{display:flex;min-height:18px;border-radius:4px;overflow:hidden;background:#d6e0e3}
.track span{background:var(--teal)}.track .loss{background:#c45126}
.key{margin:9px 0 2px}.key b{display:flex;align-items:center;gap:7px}
.dot{width:9px;height:9px;background:var(--teal);border-radius:50%}
.dot.loss{background:#c45126}.dot.none{background:#a9bcc3}
.stat{display:flex;justify-content:space-between;gap:8px;align-items:baseline;margin:8px 0}
.stat b{font-size:1.32rem}.cost{font-size:2.1rem;color:var(--teal);letter-spacing:-.04em;overflow-wrap:anywhere}
.src,summary{display:grid;grid-template-columns:1.1fr repeat(4,1fr);align-items:center;gap:8px;text-align:right;overflow-wrap:anywhere}
.src{font-size:.8rem;margin:14px 0 4px;color:var(--muted)}
.src>:first-child,summary>:first-child{text-align:left}
details{border-top:1px solid var(--rule)}summary{cursor:pointer;padding:12px 0;font-weight:600;list-style:none}
summary::-webkit-details-marker{display:none}summary b{overflow-wrap:anywhere}summary b:before{content:'＋';color:var(--teal);margin-right:7px}
details[open] summary b:before{content:'−'}summary:focus-visible{outline:2px solid var(--teal)}
summary:hover,details[open] summary{color:var(--teal)}
.panel{padding:13px 15px 15px;border-radius:7px;background:#f0f6f4;margin-bottom:14px;overflow-wrap:anywhere}
.panel p{font-size:.9rem}.panel ul{margin:8px 0 0;padding-left:22px;font-size:.89rem}
footer{padding:5px 0 20px;max-width:91ch}
@media(max-width:700px){main,header>div{padding:20px 14px}main{grid-template-columns:minmax(0,1fr);gap:10px}
section{padding:16px}.metrics{grid-template-columns:repeat(2,minmax(0,1fr));row-gap:14px}
.metrics div:nth-child(3){padding-left:0;border-left:0}.key{gap:6px;align-items:start;flex-direction:column}
.src,summary{grid-template-columns:1.2fr 1fr 1fr 1fr 1fr;gap:4px;font-size:.8rem}.src{font-size:.72rem}
summary b:before{margin-right:3px}.brand{font-size:.7rem;letter-spacing:.055em}dd{font-size:1.65rem}}
@media print{body{background:white}section,details{break-inside:avoid}.track{print-color-adjust:exact}}
"""


def render_impact(report, *, demo=False):
    """Emit only aggregate counts, costs and source transfers. No per-request IDs."""
    n = report["requested"]
    before, after = report["assigned_before"], report["assigned_after"]
    lost, missing = before - after, n - before
    direction = {"out": "From sources", "in": "Toward sources", "either": "Two-way travel"}[report["direction"]]
    budget = "Any cost" if report["max_cost"] is None else f'Cost limit {report["max_cost"]:,}'
    title = "Demo network" if demo else "Closure scenario"
    changes = ""
    if "changed_routes" in report:
        changes = f'<p class="stat"><span>Different route IDs (primary)</span><b>{report["changed_routes"]:,}</b></p>'
    protection = ""
    if "protected_after" in report:
        protection = f"""<section class="wide"><h2>Backup coverage</h2>
<dl class="metrics"><div><dt>Two sources before</dt><dd>{report['protected_before']:,}</dd></div>
<div><dt>Two sources after</dt><dd>{report['protected_after']:,}</dd></div>
<div><dt>Kept one source</dt><dd class="lost">{len(report['newly_exposed_targets']):,}</dd></div>
<div><dt>Lost both sources</dt><dd class="lost">{len(report['lost_both_targets']):,}</dd></div></dl>
<p class="note">These counts follow requests that originally had two sources.
Routes from different sources can share roads and junctions.</p></section>"""
    moves = {}
    for move in report["transfers"]:
        moves.setdefault(move["source"], []).append(move)
    parts = [f"""<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DSADB · Closure impact</title><style>{STYLE}</style></head>
<body><header><div><div class="brand"><span>DSADB / Graph</span><span>{title}</span></div>
<h1>Coverage after closures</h1>
<p>Requested exclusions cover {report['vertex_ids_requested']:,} vertex IDs and {report['edge_ids_requested']:,} edge IDs.
The comparison uses the same graph snapshot on both sides.</p></div></header>
<main><section class="wide"><div class="heading"><h2>Service coverage</h2>
<p class="note">{direction} · {escape(budget)}</p></div>
<dl class="metrics"><div><dt>Requests</dt><dd>{n:,}</dd></div>
<div><dt>Served before</dt><dd>{before:,}</dd></div>
<div><dt>Served after</dt><dd class="green">{after:,}</dd></div>
<div><dt>Newly unserved</dt><dd class="lost">{lost:,}</dd></div></dl>
<div class="track" aria-hidden="true"><span style="width:{100*after/max(n,1):.5f}%"></span>
<span class="loss" style="width:{100*lost/max(n,1):.5f}%"></span></div>
<div class="key"><b><i class="dot"></i>{after:,} still served</b><b><i class="dot loss"></i>{lost:,} lost service</b>
<b><i class="dot none"></i>{missing:,} already unserved</b></div></section>
<section><h3>Still served</h3>
<p class="stat"><span>Different source</span><b>{report["changed_source"]:,}</b></p>
<p class="stat"><span>Higher cost</span><b>{report["higher_cost"]:,}</b></p>{changes}
<p class="note">These groups can overlap.</p></section>
<section><h3>Additional travel cost</h3><b class="cost">+{report['extra_cost']:,}</b>
<p class="note">Sum of cost increases for requests that still have service.
Lost requests contribute no travel cost to this comparison.</p></section>{protection}
<section class="wide"><h2>Impact by source</h2>
<p class="note">Expand a source to see where its requests went. Sources with the most losses appear first.</p>
<div class="src"><span>Source</span><span>Before</span><span>After</span><span>Moved</span><span>Lost</span></div>"""]
    ordered = sorted(report["by_source"], key=lambda g: (-g["lost"], -g["transferred"], g["source"]))
    for index, row in enumerate(ordered):
        source = row["source"]
        opened = " open" if not index else ""
        parts.append(f'<details{opened}><summary><b>{source:,}</b><span>{row["before"]:,}</span>'
                     f'<span>{row["after"]:,}</span><span>{row["transferred"]:,}</span>'
                     f'<span class="lost">{row["lost"]:,}</span></summary><div class="panel">'
                     f'<p>Received {row["gained"]:,} requests from other sources. '
                     f'Of its original requests, {row["higher_cost"]:,} now cost more '
                     f'for a total increase of {row["extra_cost"]:,}.</p>')
        if "newly_exposed" in row:
            parts.append(f'<p>Among its requests with a backup, {row["newly_exposed"]:,} now have '
                         f'one source and {row["lost_both"]:,} lost both.</p>')
        if source in moves:
            parts.append("<ul>")
            for move in sorted(moves[source], key=lambda m: (-m["requests"], m["destination"])):
                parts.append(f'<li>To source {move["destination"]:,} · {move["requests"]:,} transferred '
                             f'· +{move["extra_cost"]:,} cost</li>')
            parts.append("</ul>")
        parts.append("</div></details>")
    if not ordered:
        parts.append('<p class="note">No requests were assigned in either scenario.</p>')
    parts.append("""</section><footer>All closures apply together. Closing a vertex removes its incident roads.
Repeated targets count as separate requests. An absent, hidden, unreachable or over-budget target is unserved.
The report omits individual target lists and route IDs.</footer></main></body></html>""")
    return "".join(parts)
