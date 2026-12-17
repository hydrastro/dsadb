"""Measure deadline-aware integer maps, equivalent SQL, and ordered cleanup."""
import argparse
import base64
from datetime import datetime, timezone
import hashlib
import html
import json
import os
from pathlib import Path
import platform
import random
from statistics import median
import tempfile
from time import perf_counter_ns

from ranges import engine

NOW = "2040-01-01 00:00:00"
GET = f"SELECT v FROM t WHERE k=? AND (e IS NULL OR e>TIMESTAMP '{NOW}')"
READS = ("Cached SQL", "Map get", "Map get_many")
SWEEPS = ("Sweep", "Sweep band", "Sweep page")


def setup(dsadb, path, n):
    with dsadb.connect(live=path) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT,e TIMESTAMP(6))")
        db.execute(f"""INSERT INTO t SELECT value,
            CASE WHEN value%13=0 THEN NULL ELSE value END,
            CASE WHEN value%4=0 THEN TIMESTAMP '{NOW}'
                 WHEN value%4=1 THEN TIMESTAMP '2040-01-01 00:01:00'
                 ELSE NULL END FROM generate_series(1,{n})""")
        db.vacuum_indexed()


def measure(dsadb, path, mode, method, keys, args):
    chunks = [keys[i:i+args.batch] for i in range(0,len(keys),args.batch)]
    want = [dsadb.MISSING if k > args.rows or k%4==0 else None if k%13==0 else k for k in keys]
    count = min(args.sweep,args.rows//4)
    sweep = method in SWEEPS
    with dsadb.connect(live=path,paged_write=mode=="paged") as db:
        db.set_clock(NOW)
        m = db.kv("t","k","v",expiry="e") if method!="Cached SQL" else None
        for i in range(args.repeat+1):
            visited = None
            if sweep:
                db.execute("BEGIN")
            before = db.indexed_stats if mode=="paged" else {}
            start = perf_counter_ns()
            if method=="Cached SQL":
                got = [db.execute(GET,(k,)) for k in keys]
            elif method=="Map get":
                got = [m.get(k) for k in keys]
            elif method=="Map get_many":
                got = [m.get_many(chunk) for chunk in chunks]
            elif method=="Sweep":
                got = m.sweep(limit=count)
            elif method=="Sweep band":
                got = m.sweep_range(1,4*count,limit=count)
            else:
                visited, got, continuation = m.sweep_page(1,args.rows,limit=4*count)
            ns = perf_counter_ns()-start
            after = db.indexed_stats if mode=="paged" else {}
            if method=="Cached SQL":
                got = [r[0][0] if r else dsadb.MISSING for r in got]
            elif method=="Map get_many":
                got = [x for chunk in got for x in chunk]
            if sweep:
                if got!=count or db.changes!=count:
                    raise RuntimeError("incorrect sweep size")
                if method=="Sweep page" and (visited!=4*count or
                                             continuation!=(4*count if 4*count<args.rows else None)):
                    raise RuntimeError("incorrect sweep page bounds")
                remaining = db.execute("SELECT k FROM t ORDER BY k")
                if remaining != [(k,) for k in range(1,args.rows+1) if k%4 or k>4*count]:
                    raise RuntimeError("incorrect deadline tie order")
                db.execute("ROLLBACK")
            elif got!=want:
                raise RuntimeError(f"visibility mismatch in {mode} {method}")
            del got
            if i:
                yield dict(mode=mode,method=method,repeat=i,ns=ns,visited=visited,
                           operations=count if sweep else len(keys),
                           data_reads=after.get("data_reads",0)-before.get("data_reads",0),
                           index_reads=after.get("index_reads",0)-before.get("index_reads",0))


def report(folder, runs, meta):
    opts = meta["options"]
    parts = []
    for mode in ("resident","paged"):
        def metric(name, key):
            return median(row[key] for row in runs if row["mode"]==mode and row["method"]==name)
        times = {name:metric(name,"ns")/1e6 for name in READS}
        parts.append(f'<h2>{mode.capitalize()} writer</h2>')
        for name, elapsed in times.items():
            rate = opts["queries"]*1000/elapsed
            pct = elapsed/max(times.values())*100
            reads = (f' · {metric(name,"data_reads"):,.0f} data page misses'
                     f' · {metric(name,"index_reads"):,.0f} index page misses') if mode=="paged" else ""
            parts.append(f'<div class="label"><strong>{name}</strong><b>{elapsed:.3f} ms</b></div>'
                         f'<div class="track"><div style="width:{pct:.3f}%"></div></div>'
                         f'<small>{rate:,.0f} keys/s{reads}</small>')
        for name in SWEEPS:
            data = (f' · {metric(name,"data_reads"):,.0f} data page misses'
                    f' · {metric(name,"index_reads"):,.0f} index page misses') if mode=="paged" else ""
            visit = f' · {metric(name,"visited"):,} keys visited' if name=="Sweep page" else ""
            parts.append(f'<p>{name}: {metric(name,"operations"):,} identical expired rows in '
                         f'<strong>{metric(name,"ns")/1e6:.3f} ms</strong>{data}{visit}.</p>')
    links = []
    for name in ("samples.jsonl","manifest.json"):
        data = base64.b64encode((folder/name).read_bytes()).decode()
        links.append(f'<a href="data:application/octet-stream;base64,{data}" download="{name}">{name}</a>')
    return f"""<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DSADB · Key expiry</title>
<style>body{{max-width:780px;margin:3rem auto;padding:0 5%;font:16px/1.5 system-ui;color:#162f44}}
header{{border-top:5px solid #08786d;padding-top:1rem;font-weight:bold;color:#08786d}}
h1{{line-height:1.16}}h2{{border-top:1px solid #cedae1;padding-top:1rem;margin-top:2rem}}
.track{{height:14px;background:#e8eff4;margin:.3rem 0}}.track div{{height:100%;background:#08786d}}
.label{{display:flex;justify-content:space-between;margin-top:1rem}}b{{font-variant-numeric:tabular-nums}}
small{{color:#475f72}}a{{margin-right:1rem;color:#08786d}}pre{{overflow:auto;background:#edf3f7;padding:1rem}}</style>
<header>DSADB &nbsp; / &nbsp; INTEGER MAPS</header>
<h1>Reading keys with deadlines</h1>
<p>{opts['rows']:,} rows · {opts['queries']:,} random lookups · batches of {opts['batch']:,} ·
median of {opts['repeat']} timed runs. Shorter bars indicate faster reads within each writer.</p>
{''.join(parts)}
<h2>What was timed</h2>
<p>Each method reads the same keys with the clock fixed at midnight UTC on January 1, 2040.
Every fourth row expires at that instant. Another quarter expires a minute later.
Every thirteenth value is NULL. Random keys also include misses beyond the table.</p>
<p>The SQL and map point paths each make one Python call per key. Bulk calls share a clock
and pager within each batch. Elapsed time includes constructing Python results. Normalization
and verification follow the timer. Pager misses can be served by the operating system cache.</p>
<p>Sweeps select expired keys in deadline and primary key order and use a nested savepoint.
All variants remove exactly the same rows. The unrestricted sweep discovers the prefix by
deadline. The band starts with tighter bounds known to contain that prefix. The page uses the
whole key range but caps the number of inspected keys at four times the expired-row target.
Each run verifies all remaining keys
and rolls back outside the timer. These times exclude durable commit, database setup and one warmup.
They measure this build and machine.</p>
<pre>nix run .#benchmark-expiry -- --rows {opts['rows']} --queries {opts['queries']} --batch {opts['batch']} --sweep {opts['sweep']} --repeat {opts['repeat']} --seed {opts['seed']}</pre>
<p>{' '.join(links)}</p><details><summary>Build and host</summary>
<pre>{html.escape(json.dumps(meta,indent=2))}</pre></details></html>"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module",type=Path)
    parser.add_argument("--output",type=Path)
    for name, default in (("rows",10000),("queries",3000),("batch",512),("sweep",100),("repeat",5),("seed",2023)):
        parser.add_argument("--"+name,type=int,default=default)
    args = parser.parse_args()
    if not 4 <= args.rows <= 2**30 or min(args.queries,args.batch,args.sweep,args.repeat)<1:
        parser.error("use 4 to 1073741824 rows and positive counts")
    dsadb = engine(args.module)
    now = datetime.now(timezone.utc)
    folder = args.output or Path("bench-results") / now.strftime("expiry-%Y%m%d-%H%M%S-%f")
    folder.mkdir(parents=True,exist_ok=True)
    if any((folder/f).exists() for f in ("manifest.json","samples.jsonl","report.html")):
        parser.error("use a fresh output directory")
    meta = dict(utc=now.isoformat(), platform=platform.platform(), python=platform.python_version(),
                sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest(),
                options={k:v for k,v in vars(args).items() if k not in ("module","output")},
                build={k:os.getenv("DSADB_"+k,"unknown") for k in
                       ("REVISION","DSA_REVISION","COMPILER","BUILD_FLAGS")})
    (folder/"manifest.json").write_text(json.dumps(meta,indent=2)+"\n")
    rng = random.Random(args.seed)
    keys = [rng.randint(1,args.rows+max(1,args.rows//8)) for _ in range(args.queries)]
    runs = []
    with tempfile.TemporaryDirectory() as path, (folder/"samples.jsonl").open("x") as stream:
        setup(dsadb,path,args.rows)
        for mode in ("resident","paged"):
            methods = [*READS,*SWEEPS]
            rng.shuffle(methods)
            for name in methods:
                rows = list(measure(dsadb,path,mode,name,keys,args))
                for row in rows:
                    print(json.dumps(row),file=stream)
                stream.flush()
                runs.extend(rows)
                print(mode,name,round(median(r["ns"] for r in rows)/1e6,3),"ms",flush=True)
    (folder/"report.html").write_text(report(folder,runs,meta),encoding="utf-8")
    print(folder/"report.html")


if __name__=="__main__":
    main()
