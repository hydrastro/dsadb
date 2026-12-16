"""Measure integer map calls and cached SQL against the same indexed table."""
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
import tempfile
from time import perf_counter_ns

GET = "SELECT v FROM t WHERE k=?"
PUT = "INSERT INTO t(k,v) VALUES(?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v"
CAS = "UPDATE t SET v=? WHERE k=? AND v=?"
WORK = ("get", "get_many", "put", "compare_exchange")


def time_case(engine, path, mode, workload, method, data, args):
    keys, batches, writes, swaps, final, matches = data
    with engine.connect(live=path, paged_write=mode=="paged") as db:
        m = db.kv("t", "k", "v")
        # Warm the relevant plans, discard writes, then time just the calls.
        db.execute("BEGIN")
        db.execute(GET, (1,))
        db.lookup_integers(GET, [1])
        db.execute(PUT, (1,1))
        db.execute(CAS, (1,1,1))
        m.get(1)
        m.get_many([1])
        m.put(1,1)
        m.compare_exchange(1,1,1)
        db.execute("ROLLBACK")
        db.execute("BEGIN")
        direct = method == "map"
        if workload == "get":
            start = perf_counter_ns()
            if direct:
                got = [m.get(k) for k in keys]
            else:
                got = [db.execute(GET,(k,)) for k in keys]
            elapsed = perf_counter_ns()-start
            if not direct:
                got = [r[0][0] if r else engine.MISSING for r in got]
        elif workload == "get_many":
            start = perf_counter_ns()
            if direct:
                result = [m.get_many(chunk) for chunk in batches]
            else:
                result = [db.lookup_integers(GET,chunk) for chunk in batches]
            elapsed = perf_counter_ns()-start
            got = [x for batch in result for x in batch]
            if not direct:
                got = [v if hit else engine.MISSING for hit,v in got]
        elif workload == "put":
            start = perf_counter_ns()
            if direct:
                for k,v in writes:
                    m.put(k,v)
            else:
                for pair in writes:
                    db.execute(PUT,pair)
            elapsed = perf_counter_ns()-start
        else:
            start = perf_counter_ns()
            if direct:
                outcomes = [m.compare_exchange(k,e,v) for v,k,e in swaps]
            else:
                outcomes = []
                for item in swaps:
                    db.execute(CAS,item)
                    outcomes.append(bool(db.changes))
            elapsed = perf_counter_ns()-start
            if outcomes != matches:
                raise RuntimeError("compare-exchange outcomes differ")
        if workload.startswith("get"):
            if got != [k if k <= args.rows else engine.MISSING for k in keys]:
                raise RuntimeError("lookup results differ")
        else:
            actual = db.execute("SELECT k,v FROM t ORDER BY k")
            if actual != sorted(final[workload].items()):
                raise RuntimeError("post-write rows differ")
        db.execute("ROLLBACK")
        if db.execute("SELECT COUNT(*),SUM(v) FROM t") != [(args.rows, args.rows*(args.rows+1)//2)]:
            raise RuntimeError("rollback changed table")
        return dict(mode=mode, workload=workload, method=method, ns=elapsed,
                    operations=args.operations, ops_per_second=args.operations*1e9/elapsed)


def fixture(args, rng):
    n = args.rows
    keys = [rng.randint(1,n)+(n if i%10 == 0 else 0) for i in range(args.operations)]
    batches = [keys[i:i+args.batch] for i in range(0,len(keys),args.batch)]
    writes = [(k,-i) for i,k in enumerate(keys)]
    original = {k:k for k in range(1,n+1)}
    put = original.copy()
    put.update(writes)
    swaps, matches = [], []
    for i,k in enumerate(keys):
        expected = original.get(k,0) if i%4 else -args.operations-1
        swaps.append((-i,k,expected))
        match = original.get(k) == expected
        matches.append(match)
        if match:
            original[k] = -i
    return keys,batches,writes,swaps,{"put":put,"compare_exchange":original},matches


def durable_case(engine, mode, method, data, size, args):
    """Time completed, synchronous commits on a fresh copy per case."""
    writes, expected = data[2], data[4]["put"]
    direct = method == "map"
    chunks = [writes[i:i+size] for i in range(0,len(writes),size)]
    if direct and size > 1:
        chunks = [[("put",k,v) for k,v in chunk] for chunk in chunks]
    with tempfile.TemporaryDirectory() as work:
        with engine.connect(live=work) as db:
            db.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT)")
            db.execute(f"INSERT INTO t SELECT value,value FROM generate_series(1,{args.rows})")
            db.vacuum_indexed()
        with engine.connect(live=work, paged_write=mode=="paged") as db:
            db.execute("SET synchronous_commit=on")
            m = db.kv("t","k","v")
            if mode == "paged":
                serial = db.live_view_stats["serial"]
            times = []
            for chunk in chunks:
                start = perf_counter_ns()
                if size == 1:
                    if direct:
                        m.put(*chunk[0])
                    else:
                        db.execute(PUT,chunk[0])
                elif direct:
                    m.apply(chunk)
                else:
                    db.execute("BEGIN")
                    for pair in chunk:
                        db.execute(PUT,pair)
                    db.execute("COMMIT")
                times.append(perf_counter_ns()-start)
            if db.in_transaction:
                raise RuntimeError("batch left transaction open")
            if mode == "paged" and db.live_view_stats["serial"] != serial+len(chunks):
                raise RuntimeError("unexpected number of committed WAL segments")
        with engine.connect(live=work) as reopened:
            if reopened.execute("SELECT k,v FROM t ORDER BY k") != sorted(expected.items()):
                raise RuntimeError("durable write stream failed reopen comparison")
    return dict(mode=mode, method=method, workload="durable_put", operations=args.operations,
                batch=size, commits=len(chunks), ns=sum(times), ops_per_second=args.operations*1e9/sum(times),
                p95_batch_us=sorted(times)[(95*len(times)-1)//100]/1000)


def durable_table(runs):
    rows = []
    for mode in ("resident","paged"):
        for size in sorted({r["batch"] for r in runs if r["workload"]=="durable_put"}):
            for method in ("map","sql"):
                selected = [r for r in runs if r["workload"]=="durable_put" and
                            (r["mode"],r["batch"],r["method"]) == (mode,size,method)]
                rate = median(r["ops_per_second"] for r in selected)
                latency = median(r["p95_batch_us"] for r in selected)
                rows.append(f"<tr><td>{mode}</td><td>{method.upper()}</td><td>{size:,}</td>"
                            f"<td>{selected[0]['commits']:,}</td><td>{rate:,.0f}</td><td>{latency:,.1f}</td></tr>")
    return "".join(rows)


def write_report(folder, runs, meta):
    opts = meta["options"]
    blocks = []
    for mode in ("resident","paged"):
        data = {(w,method):median(r["ops_per_second"] for r in runs
                if (r["mode"],r["workload"],r["method"]) == (mode,w,method))
                for w in WORK for method in ("map","sql")}
        blocks.append(f'<h2>{mode.capitalize()} writer</h2>')
        for w in WORK:
            peak = max(data[w,"map"],data[w,"sql"])
            blocks.append(f'<h3>{w} <small>{data[w,"map"]/data[w,"sql"]:.2f}× SQL rate</small></h3>')
            for method in ("map","sql"):
                value = data[w,method]
                blocks.append(f'<div>{method.upper()}<span><i class="{method}" style="width:{100*value/peak:.3f}%"></i></span><b>{value:,.0f}</b></div>')
    downloads = []
    for name in ("samples.jsonl","manifest.json"):
        encoded = base64.b64encode((folder/name).read_bytes()).decode()
        downloads.append(f'<a href="data:application/octet-stream;base64,{encoded}" download="{name}">{name}</a>')
    (folder/"report.html").write_text(f"""<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DSADB · Integer maps and SQL</title>
<style>
body{{font:16px/1.5 system-ui;color:#192e43;margin:3rem auto;max-width:840px;padding:0 4%}}
h1{{line-height:1.15}}h2{{margin:1.7em 0 0;border-top:3px solid #087770;padding-top:.45em}}
small{{float:right;color:#456682}}div{{display:grid;grid-template-columns:3em 1fr 7em;gap:.6em;align-items:center}}
span{{background:#eef2f6}}i{{display:block;height:14px;background:#4868a5}}i.map{{background:#087770}}
b{{text-align:right;font-variant-numeric:tabular-nums}}pre{{overflow:auto;background:#eef2f6;padding:1em}}
a{{color:#087770;margin-right:1em}}h3{{margin-bottom:.2em}}
section,pre{{overflow:auto}}table{{border-collapse:collapse;width:100%;font-variant-numeric:tabular-nums}}
td,th{{border-bottom:1px solid #d5e0e9;text-align:right;padding:.55em}}th{{background:#eef2f6}}
</style><header>DSADB &nbsp; / &nbsp; K01</header><h1>Integer maps and cached SQL</h1>
<p>{opts['rows']:,} initial rows · {opts['operations']:,} calls or keys per case ·
{opts['repeat']} repetitions · {opts['batch']} keys per batch</p>
<p>Median operations per second. Longer bars are faster. Each pair has its own scale.
Batch rates count keys. The SQL batch read path uses <code>lookup_integers</code>.</p>
<h2>Synchronous writes</h2>
<p>Median committed puts per second and median p95 latency per group, including commit.
Every case started on a fresh indexed table. A resident reopen verified every key and value.</p>
<section><table><thead><tr><th>Writer</th><th>API</th><th>Group size</th><th>Commits</th>
<th>Puts/s</th><th>Group p95 µs</th></tr></thead><tbody>{durable_table(runs)}</tbody></table></section>
<p>Group size one uses autocommit. Larger groups use <code>apply</code> or SQL BEGIN and COMMIT.
These measurements include first use of the plans. Sync latency depends on the host filesystem.</p>
<h2>Within a transaction</h2>{''.join(blocks)}
<h2>How to read these numbers</h2>
<p>Python calls the same compiled DSADB module with a warm plan for each API.
The get and put streams target an initially missing key every tenth operation.
Compare-exchange tests both matches and mismatches. Timing includes Python result construction.
The bar charts cover cases inside an explicit transaction that rolls back after validation.
Open, warmup, result checks, rollback and durable commit costs are excluded.</p>
<p>Every read, compare-exchange outcome and final write set agreed with the independent reference.
All cases passed row count and value sum checks after rollback.</p>
<pre>nix run .#benchmark-kv -- --rows {opts['rows']} --operations {opts['operations']} --repeat {opts['repeat']} --batch {opts['batch']} --seed {opts['seed']}</pre>
<p>{' '.join(downloads)}</p><details><summary>Build and host</summary>
<pre>{html.escape(json.dumps(meta,indent=2))}</pre></details></html>""",encoding="utf-8")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--module", type=Path)
    p.add_argument("--output", type=Path)
    p.add_argument("--rows", type=int, default=10000)
    p.add_argument("--operations", type=int, default=1000)
    p.add_argument("--batch", type=int, default=64)
    p.add_argument("--repeat", type=int, default=3)
    p.add_argument("--seed", type=int, default=2023)
    args = p.parse_args()
    if min(args.rows,args.operations,args.batch,args.repeat)<1 or args.rows>2**30-1 or args.operations>2**31-1:
        p.error("positive counts required with keys and values in INTEGER range")
    if args.module:
        spec = importlib.util.spec_from_file_location("dsadb",args.module)
        dsadb = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(dsadb)
    else:
        import dsadb
    now = datetime.now(timezone.utc)
    out = args.output or Path("bench-results") / now.strftime("kv-%Y%m%d-%H%M%S-%f")
    out.mkdir(parents=True,exist_ok=True)
    if any((out/name).exists() for name in ("report.html","manifest.json","samples.jsonl")):
        p.error("use a fresh output directory")
    meta = dict(utc=now.isoformat(), platform=platform.platform(), python=platform.python_version(),
                sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest(),
                options={k:v for k,v in vars(args).items() if k not in ("module","output")},
                build={k:os.getenv("DSADB_"+k,"unknown") for k in
                       ("REVISION","DSA_REVISION","COMPILER","BUILD_FLAGS")})
    (out/"manifest.json").write_text(json.dumps(meta,indent=2)+"\n")
    runs = []
    rng = random.Random(args.seed)
    with tempfile.TemporaryDirectory() as work, (out/"samples.jsonl").open("x") as samples:
        with dsadb.connect(live=work) as db:
            db.execute("CREATE TABLE t(k INT PRIMARY KEY,v INT)")
            db.execute(f"INSERT INTO t SELECT value,value FROM generate_series(1,{args.rows})")
            db.vacuum_indexed()
        order = [(m,w,k) for m in ("resident","paged") for w in WORK for k in ("sql","map")]
        for repeat in range(1,args.repeat+1):
            data = fixture(args,rng)
            rng.shuffle(order)
            for mode,w,method in order:
                row = time_case(dsadb,work,mode,w,method,data,args)
                row["repeat"] = repeat
                runs.append(row)
                print(json.dumps(row),file=samples,flush=True)
                print(json.dumps(row),flush=True)
            durable = [(mode,method,n) for mode in ("resident","paged")
                       for method in ("map","sql") for n in sorted({1,args.batch})]
            rng.shuffle(durable)
            for mode,method,n in durable:
                row = durable_case(dsadb,mode,method,data,n,args)
                row["repeat"] = repeat
                runs.append(row)
                print(json.dumps(row),file=samples,flush=True)
                print(json.dumps(row),flush=True)
    write_report(out,runs,meta)
    print(out/"report.html")


if __name__ == "__main__":
    main()
