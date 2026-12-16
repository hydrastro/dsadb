"""Measure checkpoint deferral under overlapping, fixed paged read views."""
import argparse
import base64
from contextlib import ExitStack
from datetime import datetime, timezone
import hashlib
import html
import importlib.util
import json
import math
import os
from pathlib import Path
import platform
import random
import statistics
import tempfile
from time import perf_counter_ns


def check(db, expected):
    got = db.execute("SELECT n FROM t WHERE k=1")
    if got != [(expected,)]:
        raise RuntimeError(f"view changed or stale: expected {expected}, got {got}")


def run(engine, args, readers, repeat):
    with tempfile.TemporaryDirectory() as work:
        with engine.connect(live=work) as db:
            db.execute("CREATE TABLE t(k INT PRIMARY KEY,n INT)")
            db.execute(f"INSERT INTO t SELECT value,0 FROM generate_series(1,{args.rows})")
            db.vacuum_indexed()
        with engine.connect(live=work, paged_write=True) as db:
            db.execute(f"SET checkpoint_pages={args.checkpoint_pages}")
            initial = db.live_view_stats
            schedule = {i * args.commits // readers for i in range(readers)}
            held, captures, commits = [], [], []
            with ExitStack() as stack:
                for i in range(args.commits):
                    if i in schedule:
                        start = perf_counter_ns()
                        view = engine.connect(live=work, reader=True)
                        elapsed = perf_counter_ns() - start
                        stack.callback(view.close)
                        check(view, i)
                        held.append((view, i))
                        captures.append(dict(after_commit=i, open_ns=elapsed,
                                             serial=view.live_view_stats["serial"]))
                    params = (i + 1,)
                    start = perf_counter_ns()
                    db.execute("UPDATE t SET n=? WHERE k=1", params)
                    elapsed = perf_counter_ns() - start
                    stats = db.live_view_stats
                    if stats["serial"] != initial["serial"] + i + 1:
                        raise RuntimeError("unexpected commit serial")
                    commits.append(dict(commit=i+1, update_ns=elapsed, **stats))
                    for view, version in held:
                        check(view, version)
                with engine.connect(live=work, reader=True) as latest:
                    check(latest, args.commits)
                if held and commits[-1]["checkpoints"]:
                    raise RuntimeError("checkpoint ran with an active read view")
            start = perf_counter_ns()
            db.execute("CHECKPOINT")
            drain = perf_counter_ns() - start
            if db.live_view_stats["wal_pages"] != 2:
                raise RuntimeError("WAL did not drain")
        with engine.connect(live=work) as db:
            check(db, args.commits)
            totals = db.execute("SELECT COUNT(*), SUM(n) FROM t")
            if totals != [(args.rows, args.commits)]:
                raise RuntimeError(f"reopen totals {totals}")
            db.integrity_check()
        times = sorted(c["update_ns"] for c in commits)
        summary = dict(readers=readers, repeat=repeat, rows=args.rows, commits=args.commits,
                       checkpoint_pages=args.checkpoint_pages,
                       p50_us=statistics.median(times)/1000,
                       p95_us=times[math.ceil(0.95 * len(times))-1]/1000,
                       open_us=statistics.median(c["open_ns"] for c in captures)/1000 if captures else None,
                       peak_post_commit_pages=max(c["wal_pages"] for c in commits),
                       checkpoints=commits[-1]["checkpoints"], deferred=commits[-1]["deferred"],
                       drain_us=drain/1000)
        return dict(summary=summary, initial=initial, captures=captures, samples=commits)


def plot(runs, args):
    # All pinned cases share the same oldest reader. Only draw one of them.
    subset = [next(r for r in runs if r["summary"]["readers"] == n)
              for n in (0, args.readers[0])]
    series = [[r["initial"]["wal_pages"]] + [c["wal_pages"] for c in r["samples"]]
              for r in subset]
    peak = max(map(max, series))
    ymax = math.ceil(peak/4)*4
    x = lambda i: 64 + i*808/args.commits
    y = lambda n: 248 - n*212/ymax
    svg = ['<svg viewBox="0 0 910 300" role="img" aria-label="Logical WAL pages by commit for the first repetition">']
    for i in range(5):
        n = ymax*i//4
        svg.append(f'<path d="M64 {y(n)}H872" stroke="#d4dfeb"/>'
                   f'<text x="54" y="{y(n)+5}" text-anchor="end">{n}</text>')
    for i in sorted({args.commits*j//4 for j in range(5)}):
        svg.append(f'<text x="{x(i)}" y="270" text-anchor="middle">{i}</text>')
    for line, color in zip(series, ("#066c80", "#c64a21")):
        points = " ".join(f"{x(i):.2f},{y(n):.2f}" for i, n in enumerate(line))
        svg.append(f'<polyline points="{points}" stroke="{color}" stroke-width="2.5" fill="none"/>')
    return "".join(svg) + '<text x="64" y="18">WAL pages</text><text x="464" y="295" text-anchor="middle">Completed commits</text></svg>'


def report(out, args, runs, manifest):
    lines = []
    for n in [0] + args.readers:
        group = [r["summary"] for r in runs if r["summary"]["readers"] == n]
        def cell(key):
            if group[0][key] is None:
                return "<td>—</td>"
            value = statistics.median(row[key] for row in group)
            return f"<td>{value:,.1f}</td>" if key.endswith("_us") else f"<td>{value:,g}</td>"
        cells = "".join(cell(k) for k in ("p50_us", "p95_us", "open_us", "peak_post_commit_pages",
                                          "checkpoints", "deferred", "drain_us"))
        lines.append(f"<tr><th>{n}</th>{cells}</tr>")
    links = []
    for name in ("summary.jsonl", "runs.jsonl", "manifest.json"):
        data = base64.b64encode((out/name).read_bytes()).decode()
        links.append(f'<a href="data:application/octet-stream;base64,{data}" download="{name}">{name}</a>')
    return f"""<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>DSADB · Paged readers and checkpoint costs</title>
<style>
body{{margin:3em auto;max-width:980px;padding:0 4%;font:16px/1.5 system-ui;color:#172e42}}
h1{{line-height:1.13;font-size:clamp(2rem,4vw,3rem);margin:.35em 0}}
h2{{margin:1.4em 0 .4em}} b,a{{color:#066c80}} strong{{color:#c64a21}}
header{{border-top:5px solid #066c80;padding-top:1em}} svg{{width:100%;font-size:15px;fill:#334960}}
table{{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums}}
th,td{{text-align:right;padding:.7em;border-bottom:1px solid #d5e0e9}}
thead,pre{{background:#eff5f8}} section,pre{{overflow:auto}} pre{{padding:1em}}
a{{margin-right:1em}}p{{max-width:85ch}}small{{font-size:.875em}}
</style><header><b>DSADB &nbsp; / &nbsp; STORAGE BENCHMARK</b>
<h1>How long do old readers keep the WAL?</h1>
{args.rows:,} rows &nbsp; · &nbsp; {args.commits:,} updates per run &nbsp; · &nbsp;
{args.repeat} repetitions &nbsp; · &nbsp; checkpoint threshold {args.checkpoint_pages:,} pages</header>
<h2>WAL size after each commit</h2>
<b>● Writer alone</b> &nbsp; <strong>● Writer with {args.readers[0]} pinned reader(s)</strong>
{plot(runs, args)}
<p>Each point counts logical 4 KiB pages after automatic checkpointing, including two metadata pages.
The plot uses repetition one. All pinned runs keep their first view open from commit zero.
After readers closed, an explicit checkpoint returned every log to two pages.</p>
<h2>Latency and checkpoint activity</h2><section><table><thead><tr>
<th>Readers</th><th>Update p50 µs</th><th>Update p95 µs</th><th>Open p50 µs</th>
<th>Peak pages</th><th>Automatic</th><th>Deferred</th><th>Drain µs</th>
</tr></thead><tbody>{''.join(lines)}</tbody></table></section>
<p>Cells show medians across repetitions. Open measures reader creation.
Drain times the last explicit checkpoint. Deferred counts attempts blocked by readers.</p>
<p>The writer updates one indexed key per durable autocommit. Readers open at staggered intervals
and keep their original result through every later commit. Calls are interleaved in a single process.
Only the update call is timed for write latency. Reader queries, setup, checks, and recovery are excluded.
The benchmark measures retention costs, not parallel throughput.</p>
<p>All runs passed snapshot checks, fresh reads, resident reopen totals and integrity validation.</p>
<h2>Reproduce the run</h2><pre>nix run .#benchmark-live-views -- --rows {args.rows} --commits {args.commits} --readers {' '.join(map(str,args.readers))} --repeat {args.repeat} --checkpoint-pages {args.checkpoint_pages} --seed {args.seed}</pre>
<p>{' '.join(links)}</p><details><summary>Build and system details</summary>
<pre>{html.escape(json.dumps(manifest, indent=2))}</pre></details></html>"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--rows", type=int, default=10000)
    parser.add_argument("--commits", type=int, default=128)
    parser.add_argument("--readers", nargs="+", type=int, default=[1, 4, 8],
                        help="positive reader counts, baseline with no readers is automatic")
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--checkpoint-pages", type=int, default=32)
    parser.add_argument("--seed", type=int, default=2023)
    args = parser.parse_args()
    args.readers = sorted(set(args.readers))
    if min(args.repeat, args.rows, args.commits, *args.readers) < 1 or args.readers[-1] > args.commits:
        parser.error("positive counts required with at least one commit per reader")
    if not 1 <= args.checkpoint_pages <= 2**30:
        parser.error("checkpoint threshold must be in [1, 2^30]")
    if args.module:
        spec = importlib.util.spec_from_file_location("dsadb", args.module)
        dsadb = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(dsadb)
    else:
        import dsadb
    now = datetime.now(timezone.utc)
    out = args.output or Path("bench-results") / now.strftime("live-views-%Y%m%d-%H%M%S-%f")
    out.mkdir(parents=True, exist_ok=True)
    names = ("runs.jsonl", "summary.jsonl", "manifest.json", "report.html")
    if any((out/name).exists() for name in names):
        parser.error("use a fresh output directory")
    manifest = dict(utc=now.isoformat(), platform=platform.platform(), python=platform.python_version(),
                    sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest(),
                    options={k:v for k,v in vars(args).items() if k not in ("module", "output")},
                    build={k:os.getenv("DSADB_"+k, "unknown") for k in
                           ("REVISION", "DSA_REVISION", "COMPILER", "BUILD_FLAGS")})
    (out/"manifest.json").write_text(json.dumps(manifest, indent=2)+"\n")
    rng = random.Random(args.seed)
    runs = []
    with (out/"runs.jsonl").open("x") as raw, (out/"summary.jsonl").open("x") as summaries:
        for i in range(1, args.repeat+1):
            order = [0] + args.readers
            rng.shuffle(order)
            for n in order:
                row = run(dsadb, args, n, i)
                runs.append(row)
                print(json.dumps(row), file=raw, flush=True)
                print(json.dumps(row["summary"]), file=summaries, flush=True)
                print(json.dumps(row["summary"]), flush=True)
    (out/"report.html").write_text(report(out, args, runs, manifest), encoding="utf-8")
    print(out/"report.html")


if __name__ == "__main__":
    main()
