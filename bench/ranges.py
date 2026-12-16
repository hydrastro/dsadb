"""Ordered key scans on indexed stores with and without live edits."""
import argparse
import base64
from datetime import datetime, timezone
import hashlib
import html
import importlib.util
import json
import os
from pathlib import Path
import platform
import random
from statistics import median
import subprocess
import sys
import tempfile
from time import perf_counter_ns


def engine(module):
    if module:
        spec = importlib.util.spec_from_file_location("dsadb", module)
        db = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(db)
        return db
    import dsadb
    return dsadb


def build(dsadb, path, layout, rows, seed):
    keys = list(range(1, rows+1))
    if layout == "shuffled":
        random.Random(seed).shuffle(keys)
    with dsadb.connect(live=path) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT)")
        db.execute("BEGIN")
        db.executemany("INSERT INTO t VALUES(?,?)", ((k,k) for k in keys))
        db.execute("COMMIT")
        db.vacuum_indexed()


def edit(dsadb, path, rows):
    with dsadb.connect(live=path, paged_write=True) as db:
        db.execute("BEGIN")
        for k in range(1,rows+1,97):
            db.execute("UPDATE t SET v=NULL WHERE k=?", (k,))
        for k in range(7,rows+1,113):
            db.execute("DELETE FROM t WHERE k=?", (k,))
        db.execute("COMMIT")


def expected(job):
    lo, hi = job["bounds"]
    edited = job["state"] == "edited"
    keys = range(lo,hi+1) if job["order"]=="ASC" else range(hi,lo-1,-1)
    return [(k,None if edited and (k-1)%97 == 0 else k) for k in keys
            if not (edited and k >= 7 and (k-7)%113 == 0)][:job["limit"]]


def measure(dsadb, path, job):
    """Use one unmeasured warmup, then sample the same prepared query."""
    want = expected(job)
    low, high = job["bounds"]
    direction = job["order"]
    method = job["method"]
    limit = job["limit"]
    order = "k+0" if method == "sort" else "k"
    sql = f"SELECT k,v FROM t WHERE k BETWEEN ? AND ? ORDER BY {order} {direction} LIMIT ?"
    with dsadb.connect(live=path, reader=True) as db:
        if method=="map":
            m = db.kv("t","k","v")
            def run():
                return m.scan(low,high,limit,reverse=direction=="DESC")
        else:
            def run():
                return db.execute(sql,(low,high,limit))
        if run() != want:
            raise RuntimeError(f"warmup result mismatch in {job}")
        rows = []
        for i in range(job["repeat"]):
            before = db.indexed_stats
            start = perf_counter_ns()
            got = run()
            elapsed = perf_counter_ns() - start
            after = db.indexed_stats
            if got != want:
                raise RuntimeError(f"scan result mismatch in {job}")
            rows.append(dict(job, sample=i+1, ns=elapsed, returned=len(got),
                             peak_bytes=db.memory_stats["peak"],
                             **{k:after[k]-before[k] for k in ("data_reads","index_reads","key_probes")}))
            del got
    return rows


def worker():
    # Keep optional previous and current native modules in separate processes.
    path, module = sys.argv[2:]
    dsadb = engine(module)
    jobs = json.load(sys.stdin)
    print(json.dumps([row for job in jobs for row in measure(dsadb,path,job)]))


def report(folder, samples, meta):
    methods = ["sql","map","sort"]
    if "previous_sha256" in meta:
        methods.insert(0,"previous")
    labels = {"sql":"Current SQL","previous":"Earlier SQL","map":"Map scan","sort":"ORDER BY k+0"}
    rows = []
    for layout in ("sequential","shuffled"):
        for state in ("base","edited"):
            for direction in ("ASC","DESC"):
                subset = [r for r in samples if (r["layout"],r["state"],r["order"]) == (layout,state,direction)]
                def metric(method, key):
                    return median(r[key] for r in subset if r["method"]==method)
                times = {m:metric(m,"ns")/1e6 for m in methods}
                gain = f" · {times['previous']/times['sql']:.2f}× earlier SQL rate" if "previous" in times else ""
                rows.append(f'<h3>{layout.capitalize()} · {state} · {direction}{gain}</h3>')
                for method in methods:
                    width = 100*times[method]/max(times.values())
                    rows.append(f'<div class="row"><span>{labels[method]}</span>'
                                f'<div class="track"><i class="{method}" style="width:{width:.3f}%"></i></div>'
                                f'<b>{times[method]:,.3f} ms</b></div>')
                reads = f'{metric("sql","data_reads"):,.0f}'
                memory = f'{metric("sql","peak_bytes")/1024:,.0f} KiB'
                if "previous" in times:
                    reads = f'{metric("previous","data_reads"):,.0f} → {reads}'
                    memory = f'{metric("previous","peak_bytes")/1024:,.0f} → {memory}'
                rows.append(f'<small>{subset[0]["returned"]:,} rows · SQL data page reads {reads} · '
                            f'Peak engine memory {memory}</small>')
    downloads = []
    for name in ("samples.jsonl","manifest.json"):
        data = base64.b64encode((folder/name).read_bytes()).decode()
        downloads.append(f'<a href="data:application/octet-stream;base64,{data}" download="{name}">{name}</a>')
    args = meta["options"]
    previous = ("An earlier compiled module ran the same ordered SQL against the same files in a separate process. Arrows compare earlier and current SQL."
                if "previous_sha256" in meta else "")
    return f"""<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1"><title>DSADB · Ordered scans</title>
<style>body{{margin:3em auto;max-width:860px;padding:0 4%;font:16px/1.5 system-ui;color:#192e43}}
header,a{{color:#067466}}header{{border-top:5px solid;padding-top:1em;font-weight:700}}
h1{{line-height:1.13}}h3{{margin:1.9em 0 .45em;border-top:1px solid #d6e0ea;padding-top:.7em}}
.row{{display:grid;grid-template-columns:9em 1fr 7em;gap:.45em;align-items:center}}
.track,pre{{background:#eef3f8}}i{{display:block;background:#9cacc1;height:14px}}
.sql{{background:#067466}}.map{{background:#3e62a0}}.previous{{background:#b3572b}}
b{{text-align:right;font-variant-numeric:tabular-nums}}small{{color:#456682}}pre{{overflow:auto;padding:1em}}
a{{margin-right:1em}}@media(max-width:500px){{.row{{font-size:13px}}}}</style>
<header>DSADB &nbsp; / &nbsp; STORAGE</header><h1>Ordered reads across live edits</h1>
<p>{args['rows']:,} initial rows · up to {args['limit']:,} results · median of {args['repeat']} timed scans</p>
<p>Shorter bars mean faster scans. Each group uses its own scale. Every timed call returned the
expected ordered key and value pairs, including SQL NULLs and deletion gaps.</p>
{''.join(rows)}
<h2>How to read these results</h2>
<p>Each case opens a paged reader on an indexed live database and warms its query once.
Times include the compiled Python binding and result construction. Setup, open, and validation are excluded.
The sequential and shuffled tables contain the same rows. The edited state sets every 97th value
starting at key 1 to NULL and deletes every 113th key starting at 7.</p>
<p>Current SQL orders by the primary key. Map scan returns the same pairs. Ordering by k+0 supplies a
computed sort expression for comparison. {previous} One initial probe can cover many leaf
entries and data pages. Page reads count pager misses, including cached filesystem reads. Peak memory covers the engine handle from open through the last call. Python result objects are outside that budget.</p>
<h2>Reproduce the current build</h2>
<pre>nix run .#benchmark-ranges -- --rows {args['rows']} --limit {args['limit']} --repeat {args['repeat']} --seed {args['seed']}</pre>
<p>{' '.join(downloads)}</p><details><summary>Build and host</summary>
<pre>{html.escape(json.dumps(meta,indent=2))}</pre></details></html>"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module",type=Path)
    parser.add_argument("--previous-module",type=Path, help="optional compatible earlier Python extension")
    parser.add_argument("--output",type=Path)
    parser.add_argument("--rows",type=int,default=20000)
    parser.add_argument("--limit",type=int,default=5000)
    parser.add_argument("--repeat",type=int,default=5)
    parser.add_argument("--seed",type=int,default=2023)
    args = parser.parse_args()
    if not 16 <= args.rows <= 2**31-1 or not 1 <= args.limit <= args.rows or args.repeat < 1:
        parser.error("require 16 to 2147483647 rows, limit within 1..rows, and positive repeat count")
    dsadb = engine(args.module)
    now = datetime.now(timezone.utc)
    folder = args.output or Path("bench-results") / now.strftime("ranges-%Y%m%d-%H%M%S-%f")
    folder.mkdir(parents=True,exist_ok=True)
    if any((folder/f).exists() for f in ("manifest.json","samples.jsonl","report.html")):
        parser.error("use a fresh output directory")
    meta = dict(utc=now.isoformat(), platform=platform.platform(), python=platform.python_version(),
                sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest(),
                options={k:v for k,v in vars(args).items() if k not in ("module","previous_module","output")},
                build={k:os.getenv("DSADB_"+k,"unknown") for k in
                       ("REVISION","DSA_REVISION","COMPILER","BUILD_FLAGS")})
    if args.previous_module:
        meta["previous_revision"] = os.environ.get("DSADB_PREVIOUS_REVISION","unknown")
        meta["previous_sha256"] = hashlib.sha256(args.previous_module.read_bytes()).hexdigest()
    (folder/"manifest.json").write_text(json.dumps(meta,indent=2)+"\n")
    rng = random.Random(args.seed)
    samples = []
    cut = min(args.rows//5,(args.rows-args.limit)//2)
    with (folder/"samples.jsonl").open("x") as stream:
        for layout in ("sequential","shuffled"):
            with tempfile.TemporaryDirectory() as path:
                build(dsadb,path,layout,args.rows,args.seed)
                for state in ("base","edited"):
                    if state == "edited":
                        edit(dsadb,path,args.rows)
                    methods = ["sql","map","sort"]
                    if args.previous_module:
                        methods.append("previous")
                    rng.shuffle(methods)
                    for method in methods:
                        jobs = [dict(layout=layout,state=state,method=method,order=order,
                                     bounds=(1+cut,args.rows-cut),limit=args.limit,repeat=args.repeat)
                                for order in ("ASC","DESC")]
                        if method == "previous":
                            completed = subprocess.run([sys.executable,__file__,"--worker",path,str(args.previous_module)],
                                                       text=True,input=json.dumps(jobs),capture_output=True)
                            if completed.returncode:
                                raise RuntimeError(completed.stderr)
                            rows = json.loads(completed.stdout)
                        else:
                            rows = [r for job in jobs for r in measure(dsadb,path,job)]
                        for row in rows:
                            print(json.dumps(row),file=stream)
                        samples.extend(rows)
                        stream.flush()
                        print(layout,state,method,len(rows),"samples verified",flush=True)
    (folder/"report.html").write_text(report(folder,samples,meta),encoding="utf-8")
    print(folder/"report.html")


if __name__ == "__main__":
    if sys.argv[1:2] == ["--worker"]:
        worker()
    else:
        main()
