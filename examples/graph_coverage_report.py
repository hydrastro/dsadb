"""Render aggregate single-source outage results as an offline HTML document."""
from html import escape
import json


def render_coverage(report, *, demo=False):
    """Include source transfers only. Individual target IDs and routes stay out of the report."""
    if "protected" not in report:
        raise ValueError("the coverage report requires backup=True")
    groups = []
    by_source = {}
    for row in report["by_source"]:
        # Totals can exceed the exact integer range of a JavaScript Number.
        group = dict(id=row["source"], assigned=row["assigned"], lost=row["lost"],
                     moved=row["reassigned"], extra=f'{row["extra_cost"]:,}', transfers=[])
        by_source[group["id"]] = group
        groups.append(group)
    for row in report["transfers"]:
        by_source[row["source"]]["transfers"].append(
            [row["backup"], row["requests"], f'{row["extra_cost"]:,}'])
    groups.sort(key=lambda g: (-g["lost"], -g["assigned"], g["id"]))
    for group in groups:
        group["transfers"].sort(key=lambda t: (-t[1], t[0]))
    payload = json.dumps(dict(groups=groups, requested=report["requested"], assigned=report["assigned"]),
                         ensure_ascii=True, separators=(",", ":"), allow_nan=False)
    payload = payload.replace("<", "\\u003c").replace(">", "\\u003e").replace("&", "\\u0026")
    direction = {"out": "From sources", "in": "Toward sources", "either": "Two-way travel"}[report["direction"]]
    budget = "Any cost" if report["max_cost"] is None else f'Cost limit {report["max_cost"]:,}'
    if "vertex_ids_requested" in report:
        budget += (f' · Requested closures for {report["vertex_ids_requested"]:,} vertex IDs'
                   f' and {report["edge_ids_requested"]:,} edge IDs')
    numbers = (("Requests", report["requested"]), ("Assigned", report["assigned"]),
               ("With a backup", report["protected"]), ("Unassigned", report["requested"]-report["assigned"]))
    summary = "".join(f'<div><dt>{label}</dt><dd>{n:,}</dd></div>' for label, n in numbers)
    fallback = "".join(
        f'<tr><td>{g["id"]}</td><td>{g["assigned"]:,}</td><td>{g["moved"]:,}</td>'
        f'<td>{g["lost"]:,}</td><td>{escape(g["extra"])}</td></tr>' for g in groups)
    return (PAGE.replace("@@DATA@@", payload).replace("@@STATS@@", summary)
            .replace("@@DIRECTION@@", direction).replace("@@BUDGET@@", escape(budget))
            .replace("@@CONTEXT@@", "Demo network" if demo else "Coverage report")
            .replace("@@FALLBACK@@", fallback))


PAGE = """<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DSADB · Source coverage</title>
<style>
*{box-sizing:border-box}
:root{--ink:#122f38;--muted:#4e6970;--cool:#00715e;--warm:#aa4118;--rule:#d8e1de}
body{margin:0;background:#f3f6f4;color:var(--ink);font:16px/1.5 system-ui,sans-serif;font-variant-numeric:tabular-nums}
main,header>div{max-width:1100px;margin:auto;padding:0 36px}
header{background:#102f39;color:white;padding:26px 0 34px}
.brand,.controls,.labels,.line,.row,.foot,.context,.legend{display:flex;align-items:center;gap:12px}
.brand,.labels,.foot,.line,.context{justify-content:space-between}
.brand,.tag,h3{font-size:.77rem;letter-spacing:.1em;text-transform:uppercase;font-weight:700}
.brand{color:#acf0d6}.brand span:first-child{display:flex;align-items:center;gap:10px}
h1,h2,h3,p,dl,dd{margin:0}h1{font-size:clamp(1.8rem,4vw,2.7rem);line-height:1.16;letter-spacing:-.04em;margin:28px 0 6px}
header p{color:#d8e9e9;max-width:74ch}h2{font-size:1.27rem;letter-spacing:-.025em}
.context{flex-wrap:wrap;font-size:.86rem;color:var(--muted);margin:20px 0 8px}
dl{display:grid;grid-template-columns:repeat(4,1fr);background:white;border:1px solid var(--rule);border-radius:12px;margin:0 0 20px}
dl div{padding:16px 22px;min-width:0}dl div+div{border-left:1px solid var(--rule)}
dt,.fine,.foot,.legend{font-size:.86rem;color:var(--muted)}
dd{font-size:1.9rem;font-weight:700;letter-spacing:-.03em}
dl div:nth-child(3) dd,.green{color:var(--cool)}dl div:nth-child(4) dd,.rust{color:var(--warm)}
.layout{display:grid;grid-template-columns:minmax(0,1.04fr) minmax(0,1fr);gap:18px;align-items:start}
section{padding:23px;background:white;border-radius:12px;border:1px solid var(--rule);min-width:0}
button,input{font:inherit;color:inherit}button{cursor:pointer}button:disabled{opacity:.42;cursor:default}
button:focus-visible,input:focus-visible{outline:3px solid #175cba;outline-offset:2px}
.fine{margin:5px 0 16px}.controls{margin-top:16px}
input{max-width:100%;width:100%;border:1px solid #b8cbc8;padding:8px 11px;border-radius:7px}
.labels,.row{display:grid;grid-template-columns:1.25fr 1fr 1fr .7fr;text-align:right;gap:6px;min-width:0}
.labels{font-size:.78rem;color:var(--muted);padding:11px 9px 5px}
.row{width:100%;padding:10px 8px;background:transparent;border:1px solid transparent;border-top-color:var(--rule);font-size:.91rem}
.row:hover{background:#f1f6f4}.row[aria-pressed=true]{border:1px solid #00715e;background:#e2f5ee;border-radius:7px}
.row>:first-child,.labels>:first-child{text-align:left;overflow-wrap:anywhere}
.foot{margin-top:14px}.foot button{background:white;border:1px solid #bccbc7;padding:4px 10px;border-radius:6px}
.tag,h3{color:var(--cool)}#detail{border-top:4px solid var(--cool);padding-top:20px}
#selection{margin:5px 0 18px;font-size:1.45rem;overflow-wrap:anywhere}
.meter{height:15px;display:flex;overflow:hidden;border-radius:4px;background:#dbe5e4;margin-top:8px}
.meter span{height:100%}#moved{background:#02826c}#lost{background:#c95222}
.legend{justify-content:space-between;flex-wrap:wrap;margin:8px 0 20px}
.cost{padding:14px;background:#f0f5f4;border-radius:8px;margin:14px 0 22px}
.cost b{font-size:1.34rem;overflow-wrap:anywhere;display:block}
#transfers{max-height:300px;overflow:auto}table{width:100%;border-collapse:collapse;font-size:.88rem}
th{font-weight:500;color:var(--muted);font-size:.8rem}td,th{padding:9px 4px;text-align:right;border-bottom:1px solid var(--rule);overflow-wrap:anywhere}
td:first-child,th:first-child{text-align:left}footer{margin:22px 0 32px;max-width:95ch;color:var(--muted);font-size:.88rem}
[hidden]{display:none!important}
@media(max-width:780px){main,header>div{padding:0 16px}.layout{grid-template-columns:1fr}section{padding:16px}
dl{grid-template-columns:1fr 1fr}dl div{padding:12px 16px}dl div:nth-child(3){border-left:0}dl div:nth-child(n+3){border-top:1px solid var(--rule)}
.brand,.labels{font-size:.73rem}.row{font-size:.86rem}.brand{letter-spacing:.045em}.context{gap:4px}
h1{margin-top:20px}.foot{gap:5px}.foot button{padding:4px 7px}}
</style></head>
<body><header><div>
<div class="brand"><span><svg width="26" height="24" viewBox="0 0 26 24" aria-hidden="true">
<path d="M5 5L21 12L5 19Z" fill="none" stroke="currentColor" stroke-width="2"/>
<g fill="currentColor"><circle cx="5" cy="5" r="4"/><circle cx="21" cy="12" r="4"/><circle cx="5" cy="19" r="4"/></g>
</svg>DSADB / Graph</span><span>@@CONTEXT@@</span></div>
<h1>What if one source goes offline?</h1>
<p>Choose a source to see which requests can move to a backup, which lose service and how much the switch costs.</p>
</div></header>
<main><div class="context"><b>Current coverage</b><span>@@DIRECTION@@ · @@BUDGET@@</span></div>
<dl>@@STATS@@</dl>
<noscript><section><h2>Impact by source</h2><table><thead><tr><th>Source</th><th>Assigned</th>
<th>Moved</th><th>Lost</th><th>Extra cost</th></tr></thead><tbody>@@FALLBACK@@</tbody></table></section></noscript>
<section id="empty" hidden><h2>No assigned requests</h2><p>No source has requests to transfer.</p></section>
<div class="layout" id="workspace" hidden>
<section><h2>Choose an outage</h2><p class="fine">Sources with the most requests at risk appear first.</p>
<input id="search" type="search" placeholder="Find a source ID" aria-label="Find a source ID">
<div class="labels"><span>Source</span><span>Assigned</span><span>Moved</span><span>Lost</span></div>
<div id="list"></div>
<div class="foot"><button id="prev" type="button">Previous</button><span id="range"></span><button id="next" type="button">Next</button></div>
</section>
<section id="detail" aria-live="polite"><div class="tag">Simulated outage</div>
<h2 id="selection"></h2><div class="line"><strong id="remaining"></strong></div>
<p class="fine" id="impact"></p>
<h3>Affected requests</h3><div class="meter" aria-hidden="true"><span id="moved"></span><span id="lost"></span></div>
<div class="legend"><b class="green" id="reassigned"></b><b class="rust" id="unserved"></b></div>
<div class="cost"><span class="fine">Additional cost for transferred requests</span><b id="extra"></b></div>
<h3>Destinations</h3><div id="transfers"></div></section>
</div>
<footer>Each request counts once, including repeated targets. An outage removes the source from service.
The vertex and its roads stay open. Each transfer uses the next closest distinct source under the same cost limit.
Capacity constraints and simultaneous outages are outside this model.</footer></main>
<script type="application/json" id="data">@@DATA@@</script>
<script>
"use strict";
const elem=id=>document.getElementById(id);
const {groups,requested,assigned}=JSON.parse(elem("data").textContent);
const num=n=>n.toLocaleString("en-US");
const put=(id,value)=>{elem(id).textContent=value};
const make=(tag,text)=>{const n=document.createElement(tag); n.textContent=text; return n};
let page=0, selected=groups[0], matches=groups;
const size=8;
function show(g){
  selected=g;
  for(const button of elem("list").querySelectorAll("button"))
    button.setAttribute("aria-pressed",String(button.dataset.source===String(g.id)));
  put("selection","Source "+g.id+" offline");
  put("remaining",num(assigned-g.lost)+" of "+num(requested)+" requests still served");
  put("impact",num(requested-assigned+g.lost)+" unassigned after this outage, including "+num(requested-assigned)+" already unassigned.");
  elem("moved").style.width=(100*g.moved/g.assigned)+"%";
  elem("lost").style.width=(100*g.lost/g.assigned)+"%";
  put("reassigned",num(g.moved)+" transferred");
  put("unserved",num(g.lost)+" lost");
  put("extra","+"+g.extra);
  const target=elem("transfers");
  target.replaceChildren();
  if(!g.transfers.length){target.append(make("p","No eligible backup for these requests."));return}
  const table=document.createElement("table");
  const header=table.createTHead().insertRow();
  for(const name of ["Backup","Requests","Extra cost"]) header.append(make("th",name));
  const body=table.createTBody();
  for(const [id,n,extra] of g.transfers){
    const tr=body.insertRow();
    for(const text of [id,num(n),"+"+extra]) tr.append(make("td",text));
  }
  target.append(table);
  target.scrollTop=0;
}
function draw(){
  const start=page*size, rows=matches.slice(start,start+size), list=elem("list");
  list.replaceChildren();
  elem("prev").disabled=!page;
  elem("next").disabled=start+size>=matches.length;
  put("range",rows.length?(start+1)+"–"+(start+rows.length)+" of "+num(matches.length):"No matches");
  elem("detail").hidden=!rows.length;
  for(const g of rows){
    const button=document.createElement("button");
    button.className="row";button.dataset.source=g.id;button.type="button";
    button.setAttribute("aria-label","Source "+g.id+", "+g.assigned+" assigned, "+g.moved+" moved, "+g.lost+" lost");
    button.append(make("b",g.id),make("span",num(g.assigned)),make("span",num(g.moved)),make("b",num(g.lost)));
    button.addEventListener("click",()=>show(g));list.append(button);
  }
  if(rows.length)show(rows.includes(selected)?selected:rows[0]);
}
elem("search").addEventListener("input",e=>{
  const term=e.target.value.trim();matches=groups.filter(g=>String(g.id).includes(term));page=0;draw();
});
elem("prev").onclick=()=>{page--;draw()};
elem("next").onclick=()=>{page++;draw()};
if(groups.length){elem("workspace").hidden=false;draw()}else elem("empty").hidden=false;
</script></body></html>"""
