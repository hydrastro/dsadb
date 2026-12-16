"""One durable small transaction per fresh open of the same indexed database."""
import argparse
import base64
from datetime import datetime
import hashlib
import html
import json
import os
from pathlib import Path
import platform
import random
import shutil
import statistics
import tempfile

from indexed import invoke


def measure(a, n, work, samples):
    base = work / f"base-{n}"
    memory = str(a.memory_mib * 2**20)
    invoke(a.binary, "--database", base, "--memory-limit", memory, "--vacuum-indexed", "-e",
           "CREATE TABLE t(k INT PRIMARY KEY, v INT);"
           f"INSERT INTO t SELECT value,value%997 FROM generate_series(1,{n})")
    modes = ["resident", "paged"]
    runs = {m: [] for m in modes}
    seed = random.Random(a.seed + n)
    for r in range(a.repeat + 1):
        ids = seed.sample(range(1, n + 1), a.updates + 1)
        deleted = ids.pop()
        sql = "BEGIN;" + "".join(f"UPDATE t SET v=v+1 WHERE k={k};" for k in ids)
        sql += f"DELETE FROM t WHERE k={deleted}; INSERT INTO t VALUES({n+1},73); COMMIT;"
        keys = ",".join(map(str, [*ids, deleted, n+1]))
        select = f"SELECT k,v FROM t WHERE k IN ({keys}) ORDER BY k"
        expected = [f"{k}\t{k%997+1}" for k in sorted(ids)] + [f"{n+1}\t73"]
        for mode in (modes if r % 2 else modes[::-1]):
            with tempfile.TemporaryDirectory(dir=work) as tmp:
                db = shutil.copytree(base, Path(tmp) / "db")
                options = ["--paged-write"] if mode == "paged" else []
                args = (a.binary, "--database", db, "--memory-limit", memory)
                rows, ms, stats = invoke(*args, *options, "--scan-stats", "--memory-stats", "-e", sql + select)
                if rows[-len(expected)-1:] != ["k\tv", *expected]:
                    raise RuntimeError(f"{mode} returned {rows[-len(expected)-1:]} for {select}")
                if mode == "paged" and (stats.get("paged_commits"), stats.get("write_records"),
                        stats.get("updated"), stats.get("inserted"), stats.get("deleted")) != (
                            1, a.updates+2, a.updates, 1, 1):
                    raise RuntimeError(f"unexpected commit counters {stats}")
                # Reopen through the other recovery path outside the timed interval.
                peer = ["--paged"] if mode == "resident" else []
                after, _, _ = invoke(*args, *peer, "-e", "SELECT COUNT(*) FROM t;" + select)
                if after[-len(expected)-2:] != [str(n), "k\tv", *expected]:
                    raise RuntimeError(f"reopen disagrees with {mode} transaction")
                if r:
                    row = dict(rows=n, mode=mode, repeat=r, updated_keys=ids, deleted_key=deleted,
                               elapsed_ms=ms, **stats)
                    runs[mode].append(row)
                    print(json.dumps(row), file=samples, flush=True)
    for mode in modes:
        times = [r["elapsed_ms"] for r in runs[mode]]
        yield dict(rows=n, mode=mode, elapsed_ms=statistics.median(times),
                   min_ms=min(times), max_ms=max(times),
                   memory_peak=max(r["memory_peak"] for r in runs[mode]))


def report(out, meta, rows):
    pairs = list(zip(rows[::2], rows[1::2]))
    links = []
    for name in ("samples.jsonl", "summary.jsonl", "manifest.json"):
        data = base64.b64encode((out / name).read_bytes()).decode("ascii")
        links.append(f'<a href="data:application/octet-stream;base64,{data}" download="{name}">{name}</a>')
    metrics = [("elapsed_ms", "Median elapsed time", "ms", 1), ("memory_peak", "Peak engine memory", "KiB", 1024)]
    panels = []
    for key, label, unit, factor in metrics:
        groups = []
        for resident, paged in pairs:
            scale = max(resident[key], paged[key])
            bars = "".join(
                f'<div class="bar"><span>{r["mode"].title()}</span><div class="track">'
                f'<div class="{r["mode"]}" style="width:{100*r[key]/scale:.4f}%"></div></div>'
                f'<strong>{r[key]/factor:,.3f} {unit}</strong></div>' for r in (resident, paged))
            groups.append(f'<section><h3>{resident["rows"]:,} rows</h3>{bars}</section>')
        panels.append(f'<article><h2>{label}</h2>{"".join(groups)}</article>')
    table = "".join(
        f'<tr><td>{r["rows"]:,}</td><td>{r["mode"].title()}</td><td>{r["min_ms"]:.3f}</td>'
        f'<td>{r["elapsed_ms"]:.3f}</td><td>{r["max_ms"]:.3f}</td><td>{r["memory_peak"]:,}</td></tr>' for r in rows)
    page = """<!doctype html>
<html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>DSADB · Transactional writes</title>
<style>
*{box-sizing:border-box}body{max-width:1080px;margin:auto;padding:2rem 1rem 4rem;color:#183146;
background:#fcfcfa;font:16px/1.53 system-ui,sans-serif;font-variant-numeric:tabular-nums}
header{border-top:5px solid #006f65;padding-top:1.55rem}small{color:#006f65;letter-spacing:.13em;font-weight:700}
h1{font-size:clamp(2rem,4vw,3rem);line-height:1.1;margin:.6rem 0}h2{font-size:1.32rem}h3{font-size:.96rem;margin:.5rem 0}
p{max-width:90ch}main{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,385px),1fr));gap:2rem}
section{padding:.75rem 0;border-top:1px solid #d6dfdf}.bar{display:grid;grid-template-columns:4.7em 1fr 8.5em;
align-items:center;font-size:.88rem;margin:.45rem 0}.track{background:#e7eded}.track div{min-width:1px;height:.85rem}
strong,td,th{text-align:right}.resident{background:#445c84}.paged{background:#008473}aside{overflow:auto}
table{width:100%;border-collapse:collapse;white-space:nowrap;font-size:.92rem}thead{background:#183146;color:white}
th,td{padding:.58rem;border-bottom:1px solid #d6dfdf}td:first-child,th:first-child{text-align:left}
a{display:inline-block;background:#def0ec;color:#00584f;padding:.45rem .7rem;margin:0 .4rem .3rem 0}
pre{white-space:pre-wrap;overflow-wrap:anywhere}summary{cursor:pointer}details{margin-top:1rem}
</style><header><small>DSADB &nbsp; / &nbsp; STORAGE BENCHMARK</small>
<h1>Open, change rows and commit</h1></header>"""
    page += f"""<p>Each new process opens a fresh copy of the same indexed base, updates {meta["updates"]}
random keys, deletes one row, inserts one row, commits, checks the affected keys and closes.
Every measured transaction passed a separate reopen through the other recovery path.</p>
<main>{"".join(panels)}</main>
<p>Each pair shares a zero baseline and its own scale. Shorter bars are better.
Memory shows the highest tracked allocation peak across runs. OS caches and process overhead are excluded.</p>
<h2>Measurements</h2><aside><table><thead><tr><th>Rows</th><th>Writer</th><th>Min ms</th><th>Median ms</th>
<th>Max ms</th><th>Peak bytes</th></tr></thead><tbody>{table}</tbody></table></aside>
<p>Each mode has {meta["repeat"]} measured runs per size after one warmup. Order alternates.
Elapsed time includes CLI startup, database recovery, synchronous commit, query output and process exit.
Copying and independent verification are untimed. File caches are warm. This workload measures
short sessions and cannot predict sustained writes on a long-lived connection.</p>
<nav>{"".join(links)}</nav><details><summary>Build and machine</summary><pre>{html.escape(json.dumps(meta,indent=2))}</pre></details>
</html>"""
    (out / "report.html").write_text(page, encoding="utf-8")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--binary", default=os.environ.get("DSADB_BIN", "build/dsadb"))
    p.add_argument("--rows", nargs="+", type=int, default=[1000, 10000, 100000])
    p.add_argument("--updates", type=int, default=8)
    p.add_argument("--repeat", type=int, default=6)
    p.add_argument("--seed", type=int, default=2023)
    p.add_argument("--memory-mib", type=int, default=256)
    p.add_argument("--output", type=Path)
    a = p.parse_args()
    if min(a.rows) <= a.updates or min(a.memory_mib, a.updates, a.repeat) < 1 or max(a.rows) >= 2147483647:
        p.error("use positive counts with updates < rows < 2147483647")
    when = datetime.now().astimezone()
    out = a.output or Path("bench-results") / when.strftime("paged-writer-%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=False)
    meta = dict(date=when.isoformat(), rows=sorted(set(a.rows)), repeat=a.repeat, updates=a.updates,
                seed=a.seed, memory_mib=a.memory_mib, platform=platform.platform(), python=platform.python_version(),
                binary_sha256=hashlib.sha256(Path(a.binary).read_bytes()).hexdigest(),
                revision=os.environ.get("DSADB_REVISION", "unknown"), dsa=os.environ.get("DSADB_DSA_REVISION", "unknown"))
    (out / "manifest.json").write_text(json.dumps(meta, indent=2) + "\n")
    rows = []
    with tempfile.TemporaryDirectory() as work, (out / "samples.jsonl").open("w") as raw, \
            (out / "summary.jsonl").open("w") as summary:
        for n in meta["rows"]:
            for row in measure(a, n, Path(work), raw):
                print(json.dumps(row), file=summary, flush=True)
                print(json.dumps(row), flush=True)
                rows.append(row)
    report(out, meta, rows)
    print(out / "report.html")


if __name__ == "__main__":
    main()
