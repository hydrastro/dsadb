"""Private payload spill under a hard memory cap vs the same writes in memory."""
import argparse
import base64
import hashlib
import html
import importlib.util
import json
import os
import platform
import statistics
import tempfile
import time
from datetime import datetime
from pathlib import Path


def trial(engine, a, n, action, mode, r):
    with tempfile.TemporaryDirectory() as work:
        db = engine.connect(live=work)
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, label TEXT)")
        db.vacuum_indexed()
        db.close()
        limit = a.budget_kib * 1024 if mode == "spill" else a.reference_mib * 2**20
        threshold = a.buffer_kib * 1024 if mode == "spill" else limit
        db = engine.connect(live=work, paged_write=True, memory_limit=limit, write_memory=threshold)
        payload = "a" * (a.width - 8)

        def rows():
            for i in range(n):
                yield i, f"{i:08d}" + payload

        try:
            t0 = time.perf_counter_ns()
            db.execute("BEGIN")
            db.executemany("INSERT INTO t VALUES(?,?)", rows())
            db.execute("SAVEPOINT verify")
            db.execute("DELETE FROM t WHERE k=0")
            db.execute("ROLLBACK TO verify")
            t1 = time.perf_counter_ns()
            db.execute(action)
            t2 = time.perf_counter_ns()
            io, mem = db.paged_spill_stats, db.memory_stats
            if mem["peak"] > limit or io["active_bytes"] or (mode == "memory" and io["files"]):
                raise RuntimeError(f"unexpected counters {io} {mem}")
        finally:
            db.close()
        # Check all keys and complete contents through the resident recovery path.
        db = engine.connect(live=work, memory_limit=a.reference_mib * 2**20)
        try:
            expected = n if action == "COMMIT" else 0
            if db.execute("SELECT COUNT(*) FROM t") != [(expected,)]:
                raise RuntimeError("incorrect recovered count")
            if expected:
                for k, label in rows():
                    if db.execute("SELECT label FROM t WHERE k=?", (k,)) != [(label,)]:
                        raise RuntimeError(f"incorrect recovered value for {k}")
        finally:
            db.close()
        return dict(mode=mode, action=action, rows=n, repeat=r, payload_bytes=n*a.width,
                    limit_bytes=limit, peak_bytes=mem["peak"], stage_ms=(t1-t0)/1e6,
                    finish_ms=(t2-t1)/1e6, total_ms=(t2-t0)/1e6, io=io)


def report(out, rows, info):
    links = []
    for name in ("samples.jsonl", "summary.jsonl", "manifest.json"):
        data = base64.b64encode((out / name).read_bytes()).decode("ascii")
        links.append(f'<a href="data:application/octet-stream;base64,{data}" download="{name}">{name}</a>')
    page = """<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>DSADB · Private transaction spill</title>
<style>body{margin:auto;max-width:1060px;padding:2rem 1rem;color:#173044;
font:16px/1.53 system-ui,sans-serif;font-variant-numeric:tabular-nums}header{border-top:5px solid #006f65;
padding-top:1.55rem;font-weight:650;color:#006f65;letter-spacing:.13em;font-size:.81rem}h1{margin:.5rem 0;
font-size:clamp(2rem,4vw,3rem);line-height:1.13}h2{font-size:1.25rem}p{max-width:90ch}
table{width:100%;border-collapse:collapse;white-space:nowrap;font-size:.9rem}th,td{text-align:right;
padding:.55rem;border-bottom:1px solid #d5dfe6}td:first-child,th:first-child{text-align:left}section{overflow:auto}
thead{background:#183146;color:white}td:nth-child(3){min-width:170px}.track{background:#e8eff2;
height:.65rem}.track div{min-width:1px;height:100%}.memory{background:#445c84}.spill{background:#008473}
a{display:inline-block;background:#def0ec;color:#00584f;padding:.45rem .7rem;margin:0 .4rem .3rem 0}
pre{white-space:pre-wrap;overflow-wrap:anywhere}summary{cursor:pointer}details{margin-top:1rem}
</style><header>DSADB &nbsp; / &nbsp; TRANSACTION BENCHMARK</header><h1>How much memory does a write need?</h1>"""
    page += f"""<p>Each row carries {info["width"]:,} bytes of text. Both modes insert the same rows,
undo a delete at a savepoint, then commit or roll back the transaction. The spill run has a
{info["budget_kib"]:,} KiB engine limit and a {info["buffer_kib"]:,} KiB private payload buffer.
The in-memory reference has a {info["reference_mib"]} MiB limit.</p>"""
    for action in ("COMMIT", "ROLLBACK"):
        page += f"""<h2>{action.title()}</h2><section><table><thead><tr><th>Payload</th><th>Mode</th>
<th>Peak engine memory</th><th>Peak KiB</th><th>Temp write KiB</th>
<th>Stage ms</th><th>Finish ms</th><th>Total ms</th></tr></thead><tbody>"""
        subset = [r for r in rows if r["action"] == action]
        scale = max(r["peak_bytes"] for r in subset)
        for r in subset:
            page += f"""<tr><td>{r["payload_bytes"]/2**20:.2f} MiB</td><td>{r["mode"].title()}</td>
<td><div class="track"><div class="{r["mode"]}" style="width:{100*r["peak_bytes"]/scale:.4f}%"></div></div></td>
<td>{r["peak_bytes"]/1024:,.1f}</td><td>{r["bytes_written"]/1024:,.1f}</td><td>{r["stage_ms"]:.2f}</td>
<td>{r["finish_ms"]:.2f}</td><td>{r["total_ms"]:.2f}</td></tr>"""
        page += "</tbody></table></section>"
    page += f"""<p>Bars start at zero and share one scale per table. Memory is the highest tracked
engine allocation peak across {info["repeat"]} runs. Python, the OS page cache and stack space are excluded.
Times are separate medians and may not add up. Stage includes binding, writes and savepoint work.
Finish measures COMMIT or ROLLBACK. Database creation, opening, closing and full resident verification
are outside the timer. Each mode gets one warmup, then their order alternates.</p>
<nav>{"".join(links)}</nav><details><summary>Build and machine</summary>
<pre>{html.escape(json.dumps(info,indent=2))}</pre></details></html>"""
    (out / "report.html").write_text(page, encoding="utf-8")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--module")
    p.add_argument("--rows", nargs="+", type=int, default=[16,64,192])
    p.add_argument("--repeat", type=int, default=3)
    p.add_argument("--width", type=int, default=32768)
    p.add_argument("--budget-kib", type=int, default=512)
    p.add_argument("--buffer-kib", type=int, default=4)
    p.add_argument("--reference-mib", type=int, default=64)
    p.add_argument("--output", type=Path)
    a = p.parse_args()
    if min(*a.rows,a.repeat,a.reference_mib,a.budget_kib) < 1 or a.width < 8 or a.buffer_kib < 0:
        p.error("positive counts, width >= 8 and buffer >= 0 required")
    if a.module:
        spec = importlib.util.spec_from_file_location("dsadb", a.module)
        dsadb = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(dsadb)
    else:
        import dsadb
    when = datetime.now().astimezone()
    out = a.output or Path("bench-results") / when.strftime("paged-spill-%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=False)
    info = {k:v for k,v in vars(a).items() if k not in ("module", "output")}
    info.update(date=when.isoformat(), platform=platform.platform(), python=platform.python_version(),
                module_sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest())
    for name in ["DSADB_REVISION", "DSADB_DSA_REVISION", "DSADB_COMPILER", "DSADB_BUILD_FLAGS"]:
        info[name] = os.environ.get(name, "unknown")
    (out / "manifest.json").write_text(json.dumps(info, indent=2) + "\n")
    rows = []
    with (out / "samples.jsonl").open("w") as raw, (out / "summary.jsonl").open("w") as summary:
        for action in ("COMMIT", "ROLLBACK"):
            for n in sorted(set(a.rows)):
                runs = {"memory": [], "spill": []}
                for r in range(a.repeat+1):
                    for mode in (list(runs) if r % 2 else list(runs)[::-1]):
                        item = trial(dsadb, a, n, action, mode, r)
                        if r:
                            runs[mode].append(item)
                            print(json.dumps(item), file=raw, flush=True)
                for mode, group in runs.items():
                    row = dict(action=action, rows=n, payload_bytes=n*a.width, mode=mode,
                               peak_bytes=max(x["peak_bytes"] for x in group),
                               bytes_written=max(x["io"]["bytes_written"] for x in group))
                    for metric in ("stage_ms", "finish_ms", "total_ms"):
                        row[metric] = statistics.median(x[metric] for x in group)
                    rows.append(row)
                    print(json.dumps(row), file=summary, flush=True)
                    print(json.dumps(row), flush=True)
    report(out, rows, info)
    print(out / "report.html")


if __name__ == "__main__":
    main()
