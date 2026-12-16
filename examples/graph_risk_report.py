"""Offline aggregate report for independent graph failures."""
if __package__:
    from .graph_impact_report import STYLE
else:
    from graph_impact_report import STYLE


EXTRA = """
header p{max-width:76ch}.brand span{overflow-wrap:anywhere}
.kpi{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:16px;margin:12px 0}
.kpi>div{border-left:3px solid var(--orange);padding-left:12px}
.kpi>div+div{border-color:#ad7310}
.kpi b{display:block;font-weight:720;font-size:1.55rem;letter-spacing:-.03em}
#changed{accent-color:var(--teal);width:1em;height:1em;margin:0 6px 0 0;vertical-align:middle}
label{cursor:pointer;font-size:.92rem}
#changed:checked~.unchanged{display:none}
.src,summary{grid-template-columns:1.25fr 2fr .8fr .9fr .95fr 1.15fr;gap:12px}
.src{font-size:.82rem}.track{min-height:12px;background:#edf2f2}
.track .exposed,.dot.exposed{background:#d9981a}
.dots{display:flex;flex-wrap:wrap;gap:6px 18px;font-size:.84rem;margin:10px 0;color:var(--muted)}
.dots span{display:flex;gap:6px;align-items:center}
.panel{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:10px 18px}
details[open] .panel p{font-size:.9rem}
summary b{font-size:.98rem}
@media(max-width:700px){.src,summary{grid-template-columns:1.2fr .65fr .9fr .85fr 1fr;gap:6px}
.src{font-size:.73rem}summary .track,.src .scale{display:none}summary b{font-size:.8rem}
.panel{grid-template-columns:1fr}.kpi b{font-size:1.23rem}}
@media print{label,#changed{display:none}#changed:checked~.unchanged{display:block}}
"""


def name(row):
    kind = {"vertex": "Vertex", "edge": "Road"}[row["kind"]]
    return f'{kind} {row["id"]:d}'


def entry(row, report, scale):
    lost, exposed = row["lost"], row["newly_exposed"]
    served = report["assigned_before"] - lost
    protected = report["protected_before"] - row["lost_both"] - exposed
    changed = lost or exposed or row["higher_cost"] or row["changed_source"]
    return f"""<details class="{'changed' if changed else 'unchanged'}"><summary><b>{name(row)}</b>
<span class="track" aria-hidden="true"><span class="loss" style="width:{100*lost/scale:.4f}%"></span>
<span class="exposed" style="width:{100*exposed/scale:.4f}%"></span></span>
<span class="{'lost' if lost else ''}">{lost:,d}</span><span>{exposed:,d}</span>
<span>{row['changed_source']:,d}</span><span>{row['extra_cost']:,d}</span></summary>
<div class="panel"><p>Still served <b>{served:,d}</b> of {report['requested']:,d} requests.
Of those still served, <b>{protected:,d}</b> have a backup.</p>
<p>Of the {lost:,d} newly unserved, <b>{row['lost_both']:,d}</b> had two sources.
Among requests still served, <b>{row['higher_cost']:,d}</b> cost more.</p></div></details>"""


def render_risk(report, *, demo=False):
    """Include candidate IDs and counts. Omit individual routes and assignments."""
    rows = report["ranking"]
    direction = {"out": "From sources", "in": "Toward sources", "either": "Two-way travel"}[report["direction"]]
    limit = report["max_cost"]
    budget = "Any cost" if limit is None else f"Cost limit {limit:,d}"
    loss = sum(bool(r["lost"]) for r in rows)
    backup = sum(bool(r["newly_exposed"] or r["lost_both"]) for r in rows)
    scale = max([1] + [r["lost"] + r["newly_exposed"] for r in rows])
    headline = "No candidates to rank"
    if rows:
        top = rows[0]
        if top["lost"] or top["newly_exposed"] or top["changed_source"] or top["higher_cost"]:
            headline = (f'Closing <b>{name(top)}</b> leaves <b>{top["lost"]:,d}</b> more requests unserved. '
                        f'Another <b>{top["newly_exposed"]:,d}</b> keep service but lose their backup.')
        else:
            headline = "No candidate changes service, backup availability, primary source or cost."
    items = "".join(entry(row, report, scale) for row in rows)
    return f"""<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DSADB · Independent closures</title><style>{STYLE}{EXTRA}</style></head>
<body><header><div><div class="brand"><span>DSADB / {'Demo network' if demo else 'Graph analytics'}</span>
<span>{direction} · {budget}</span></div><h1>Which closures disrupt service?</h1>
<p>Each row closes one road or vertex while keeping the rest of the network open.
A backup comes from a second source and can share roads with the primary.</p></div></header>
<main><section class="wide"><h3>Before any closure</h3><dl class="metrics">
<div><dt>Requests</dt><dd>{report['requested']:,d}</dd></div>
<div><dt>Served</dt><dd class="green">{report['assigned_before']:,d}</dd></div>
<div><dt>With backup</dt><dd>{report['protected_before']:,d}</dd></div>
<div><dt>Already unserved</dt><dd>{report['requested']-report['assigned_before']:,d}</dd></div></dl>
<h2>First in the ranking</h2><p>{headline}</p></section>
<section class="wide"><h2>{len(rows):,d} independent closures</h2>
<div class="kpi"><div><b>{loss:,d}</b> cause service loss</div>
<div><b>{backup:,d}</b> remove at least one existing backup</div></div>
<p class="note">These groups can overlap. Select a row to see how many requests keep both sources.
Transfers count changes of primary source. Added cost covers requests still served.</p>
<div class="dots"><span><i class="dot loss"></i>Lost service</span>
<span><i class="dot exposed"></i>Lost backup only</span></div>
<input id="changed" type="checkbox"><label for="changed">Hide rows with no measured change</label>
<div class="src"><span>Candidate</span><span class="scale">Impact on requests</span><span>Lost</span>
<span>Backup only</span><span>Transfers</span><span>Added cost</span></div>{items}</section>
<footer>Ranked by service loss, backup loss among those still served, added cost, then transfers.
Ties use candidate kind and signed ID. Requests can appear in several scenarios.
Never sum rows to predict simultaneous closures.</footer></main></body></html>"""
