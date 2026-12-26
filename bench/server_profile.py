"""Where the server's time goes: its waits and runs, measured by the server.

For each --engine-threads setting, a server starts on a fresh database,
pgbench builds its tables, and each workload runs for --seconds after
pg_stat_reset(): writes (pgbench's TPC-B-like transactions), reads (an
aggregate over a range of 10,000 accounts) and both at once, half the
clients each. The server's own counters (SHOW server_write_queue and the
others, docs/server.md#waits-and-lags) then give each path's count, mean,
median, p99 and largest time in microseconds, and the share each part
takes of the path's mean, the largest named:

  a statement that writes  its queue (from its bytes' arrival until it
                           ran), its waits for other transactions (row
                           locks, a held database), its run and its
                           commit's wait for the round's sync
  a read on an engine      its queue here, its wait for a copy (the part
                           until a copy had its serial: catch-up), its
                           run there, and its reply's wait for the
                           server's thread
  a copy's record          its lag from the sync until a copy applied it,
                           of which the apply itself

    python3 bench/server_profile.py --bin build/dsadb
    python3 bench/server_profile.py --bin build/dsadb --threads 0,2,4 --clients 8,32 --seconds 10

pgbench and psql come from PATH (or --pgbench, --psql); --json appends
each run's counters as JSON lines.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import engine_threads  # noqa: E402  (its server and pgbench helpers)

COUNTERS = ("server_write_queue", "server_lock_wait", "server_write_run", "server_sync_wait", "server_sync",
            "server_read_queue", "server_read_run", "engine_wait", "engine_catch_up", "engine_run",
            "engine_reply", "engine_copy_lag", "engine_apply")
COUNTS = ("engine_statements", "engine_fallbacks", "engine_unsynced")


def parse(text):
    """A counter's SHOW text as numbers: count, mean_us, p50_us, ..."""
    values = {"count": 0, "mean_us": 0.0, "p50_us": 0.0, "p99_us": 0.0, "max_us": 0.0}
    for key, value in re.findall(r"(\w+)=([\d.]+)", text):
        values[key] = float(value)
    return values


def read_counters(psql, port):
    args = [psql, "-h", "127.0.0.1", "-p", str(port), "-U", "dsadb", "-At", "-X"]
    for name in COUNTERS + COUNTS:
        args += ["-c", "SHOW " + name]
    run = subprocess.run(args + ["postgres"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    if run.returncode != 0:
        raise RuntimeError("psql failed: " + run.stderr.strip()[-400:])
    lines = run.stdout.strip().splitlines()
    if len(lines) != len(COUNTERS) + len(COUNTS):
        raise RuntimeError("unexpected SHOW output: %r" % run.stdout[-400:])
    out = {name: parse(line) for name, line in zip(COUNTERS, lines)}
    for name, line in zip(COUNTS, lines[len(COUNTERS):]):
        out[name] = int(line)
    return out


def reset(psql, port):
    subprocess.run([psql, "-h", "127.0.0.1", "-p", str(port), "-U", "dsadb", "-At", "-X", "-c",
                    "SELECT pg_stat_reset()", "postgres"], capture_output=True, stdin=subprocess.DEVNULL,
                   check=True)


def shares(parts):
    """Each part's share of their sum, as (name, mean, share), largest first."""
    total = sum(v for _, v in parts) or 1.0
    return sorted(((name, v, v / total) for name, v in parts), key=lambda p: -p[1])


def per(counters, name, count):
    """A counter's time spread over count statements (it may hold fewer)."""
    c = counters[name]
    return c["mean_us"] * c["count"] / count if count else 0.0


def report(counters):
    lines = []
    writes = counters["server_write_queue"]["count"]
    if writes:
        parts = shares([("queue", counters["server_write_queue"]["mean_us"]),
                        ("waits for others", per(counters, "server_lock_wait", writes)),
                        ("run", counters["server_write_run"]["mean_us"]),
                        ("sync wait", per(counters, "server_sync_wait", writes))])
        lines.append("  a write statement: " + ", ".join("%s %.0f us (%.0f%%)" % (n, v, 100 * s)
                                                         for n, v, s in parts))
    jobs = counters["engine_wait"]["count"]
    if jobs:
        read_queue = counters["server_read_queue"]["mean_us"]
        parts = shares([("queue here", read_queue),
                        ("catch-up", counters["engine_catch_up"]["mean_us"]),
                        ("wait for an engine", counters["engine_wait"]["mean_us"] -
                         counters["engine_catch_up"]["mean_us"]),
                        ("run", counters["engine_run"]["mean_us"]),
                        ("reply wait", counters["engine_reply"]["mean_us"])])
        lines.append("  a read on an engine: " + ", ".join("%s %.0f us (%.0f%%)" % (n, v, 100 * s)
                                                           for n, v, s in parts))
    lag = counters["engine_copy_lag"]
    if lag["count"]:
        apply = counters["engine_apply"]["mean_us"]
        lines.append("  a copy's record: lag %.0f us, of which the apply %.0f us (%.0f%%); the rest waits for "
                     "the copy's running statements" % (lag["mean_us"], apply,
                                                         100 * apply / lag["mean_us"] if lag["mean_us"] else 0))
    if counters["engine_unsynced"]:
        lines.append("  reads kept here because a commit waited for its sync: %d (engines answered %d)"
                     % (counters["engine_unsynced"], counters["engine_statements"]))
    return lines


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bin", required=True, help="the dsadb binary")
    parser.add_argument("--threads", default="0,2", help="--engine-threads settings to compare")
    parser.add_argument("--min-us", type=int, help="--engine-min-us (the server's default when not given)")
    parser.add_argument("--clients", default="8", help="pgbench client counts (a mix gives each half)")
    parser.add_argument("--seconds", type=int, default=10, help="each run's length")
    parser.add_argument("--scale", type=int, default=2, help="pgbench -i -s")
    parser.add_argument("--workloads", default="writes,reads,mixed", help="writes, reads, mixed")
    parser.add_argument("--pgbench", default=shutil.which("pgbench"), help="the pgbench binary")
    parser.add_argument("--psql", default=shutil.which("psql"), help="the psql binary")
    parser.add_argument("--json", help="each run's counters as JSON lines here too")
    args = parser.parse_args()
    if not args.pgbench or not args.psql:
        sys.exit("pgbench and psql are needed: give --pgbench PATH and --psql PATH")
    program = os.path.abspath(args.bin)
    settings = [t.strip() for t in args.threads.split(",") if t.strip()]
    counts = [int(n) for n in args.clients.split(",") if n.strip()]
    workloads = [w.strip() for w in args.workloads.split(",") if w.strip()]
    out = open(args.json, "a") if args.json else None
    print("cores here: %d; scale %d, %d s a run" % (os.cpu_count() or 1, args.scale, args.seconds))
    for threads in settings:
        with tempfile.TemporaryDirectory() as root:
            proc, port = engine_threads.start(program, root, threads, args.min_us)
            try:
                engine_threads.pgbench(args.pgbench, port, ["-i", "-s", str(args.scale), "-q"])
                proc, port = engine_threads.restart(program, root, threads, args.min_us, proc)
                script = os.path.join(root, "range.sql")
                with open(script, "w") as f:
                    f.write(engine_threads.SCRIPTS["range"])
                reads = ["-M", "prepared", "-f", script, "-D", "scale=%d" % args.scale]
                for workload in workloads:
                    for clients in counts:
                        reset(args.psql, port)
                        runs = []
                        if workload in ("writes", "mixed"):
                            n = clients if workload == "writes" else max(1, clients // 2)
                            runs.append(("writes", ["-M", "prepared", "-c", str(n), "-j", str(min(n, 2))]))
                        if workload in ("reads", "mixed"):
                            n = clients if workload == "reads" else max(1, clients - clients // 2)
                            runs.append(("reads", reads + ["-c", str(n), "-j", str(min(n, 2))]))
                        texts = {}

                        def run(name, extra):
                            texts[name] = engine_threads.pgbench(args.pgbench, port, extra, args.seconds)
                        workers = [threading.Thread(target=run, args=r) for r in runs]
                        for w in workers:
                            w.start()
                        for w in workers:
                            w.join()
                        counters = read_counters(args.psql, port)
                        tps = {name: float(re.search(r"tps = ([\d.]+)", text).group(1))
                               for name, text in texts.items()}
                        print("\nengine_threads %s, %s, %d clients: %s" % (
                            threads, workload, clients,
                            ", ".join("%s %.0f tps" % (name, value) for name, value in sorted(tps.items()))))
                        for name in COUNTERS:
                            c = counters[name]
                            if c["count"]:
                                print("  %-20s %9d  mean %9.1f  p50 %8.0f  p99 %8.0f  max %8.0f" % (
                                    name, c["count"], c["mean_us"], c["p50_us"], c["p99_us"], c["max_us"]))
                        for line in report(counters):
                            print(line)
                        if out:
                            out.write(json.dumps({"engine_threads": threads, "workload": workload,
                                                  "clients": clients, "tps": tps, "counters": counters}) + "\n")
            finally:
                proc.terminate()
                proc.wait(timeout=120)
    if out:
        out.close()


if __name__ == "__main__":
    main()
