"""The server's engine threads (--engine-threads), measured with pgbench.

For each setting given (0: none, a number, or auto), a server starts on
a fresh database, pgbench builds its tables, and each client count runs
each workload for the same time: tps, the mean latency pgbench reports
and the p99 of its per-transaction log (-l),
and the server's CPU per transaction (all its threads together). The
tables that end the run give each setting's tps beside the first one's.

    python3 bench/engine_threads.py --bin build/dsadb
    python3 bench/engine_threads.py --bin build/dsadb --threads 0,1,2,4,8 \\
        --clients 1,8,32,128 --seconds 20 --workloads point,range,mixed

Workloads:
  point  pgbench -S, prepared: a point read by primary key (quick reads
         stay with the server's engine unless --min-us 0)
  range  a prepared aggregate over a range of 10,000 accounts (slow
         reads: what the engine threads are for)
  mixed  9 range reads to 1 update of a random account, prepared
  heavy  a write that reads: an account set from an aggregate over a
         range of 2,000 accounts (slow writes, which the copies run and
         the server's engine applies)
  update a quick write: an account's balance by its key (quick writes
         stay with the server's engine unless --min-us 0)
  block  a transaction block: the heavy write, then a range read of
         5,000 accounts that sees it, then COMMIT
  tpcb   pgbench's own TPC-B-like transaction (three updates, a read and
         an insert, then COMMIT)
  serial an insert that reads: an aggregate over a range of 2,000
         accounts into a table keyed by a bigserial column (the copies
         draw its ids from values the server's engine shares with them)
A setting may end in :reads to keep writes on the server's engine
(--engine-writes off): --threads 0,2:reads,2 compares the three; and in
:nosync for the log's sync on the server's own thread (--sync-thread
off): --threads 0:nosync,0,2:nosync,2. --slow-sync-us N makes each sync
of the log take N microseconds more, as a slow disk's would (preloading
build/power-loss.so, which keeps the log's writes in memory until a sync
writes them; --preload names another path).
pgbench comes from PATH, or --pgbench. --min-us sets --engine-min-us.
--protocol sets pgbench's -M: prepared (the default), extended (a Parse
of the unnamed statement before each Bind, as libpq's PQexecParams
sends) or simple.
"""
import argparse
import glob
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

SCRIPTS = {
    "range": "\\set lo random(1, 90000 * :scale)\n"
             "SELECT count(*), sum(abalance) FROM pgbench_accounts WHERE aid BETWEEN :lo AND :lo + 10000;\n",
    "mixed": "\\set lo random(1, 90000 * :scale)\n"
             "\\set aid random(1, 100000 * :scale)\n"
             "\\set delta random(-5000, 5000)\n"
             "\\set roll random(1, 10)\n"
             "\\if :roll = 1\n"
             "UPDATE pgbench_accounts SET abalance = abalance + :delta WHERE aid = :aid;\n"
             "\\else\n"
             "SELECT count(*), sum(abalance) FROM pgbench_accounts WHERE aid BETWEEN :lo AND :lo + 10000;\n"
             "\\endif\n",
    "heavy": "\\set lo random(1, 98000 * :scale)\n"
             "\\set aid random(1, 100000 * :scale)\n"
             "UPDATE pgbench_accounts SET abalance = (SELECT count(*) + sum(abalance) % 7 FROM pgbench_accounts "
             "WHERE aid BETWEEN :lo AND :lo + 2000) WHERE aid = :aid;\n",
    "update": "\\set aid random(1, 100000 * :scale)\n"
              "\\set delta random(-5000, 5000)\n"
              "UPDATE pgbench_accounts SET abalance = abalance + :delta WHERE aid = :aid;\n",
    "block": "\\set lo random(1, 94000 * :scale)\n"
             "\\set aid random(1, 100000 * :scale)\n"
             "BEGIN;\n"
             "UPDATE pgbench_accounts SET abalance = (SELECT count(*) + sum(abalance) % 7 FROM pgbench_accounts "
             "WHERE aid BETWEEN :lo AND :lo + 2000) WHERE aid = :aid;\n"
             "SELECT count(*), sum(abalance) FROM pgbench_accounts WHERE aid BETWEEN :lo AND :lo + 5000;\n"
             "END;\n",
    "serial": "\\set lo random(1, 98000 * :scale)\n"
              "INSERT INTO bench_log (aid, total) SELECT CAST(:lo AS int), count(*) + sum(abalance) % 7 "
              "FROM pgbench_accounts "
              "WHERE aid BETWEEN :lo AND :lo + 2000;\n",
}

# Tables a workload writes besides pgbench's own, made once before it runs.
SETUP = {
    "serial": "CREATE TABLE bench_log (id bigserial PRIMARY KEY, aid int, total bigint);\n",
}


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def cpu_seconds(pid):
    """User and system CPU of the process, all its threads, in seconds."""
    with open("/proc/%d/stat" % pid) as f:
        fields = f.read().rsplit(")", 1)[1].split()
    tick = os.sysconf("SC_CLK_TCK")
    return (int(fields[11]) + int(fields[12])) / tick


SLOW = {"us": 0, "preload": None}


def start(program, root, threads, min_us):
    port = free_port()
    parts = threads.split(":")
    args = [program, "--database", os.path.join(root, "db"), "--serve", "--host", "127.0.0.1",
            "--port", str(port), "--no-socket", "--engine-threads", parts[0]]
    if "reads" in parts[1:]:
        args += ["--engine-writes", "off"]
    if "nosync" in parts[1:]:
        args += ["--sync-thread", "off"]
    if min_us is not None:
        args += ["--engine-min-us", str(min_us)]
    env = dict(os.environ)
    if SLOW["us"]:
        env["LD_PRELOAD"] = SLOW["preload"]
        env["DSADB_SLOW_SYNC_US"] = str(SLOW["us"])
    proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL, env=env)
    for _ in range(400):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return proc, port
        except OSError:
            time.sleep(0.05)
    proc.kill()
    raise RuntimeError("the server did not start")


def pgbench(path, port, extra, seconds=None):
    args = [path, "-h", "127.0.0.1", "-p", str(port), "-U", "dsadb", "-n"] + extra
    if seconds:
        args += ["-T", str(seconds)]
    run = subprocess.run(args + ["postgres"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    if run.returncode != 0:
        raise RuntimeError("pgbench failed: %s" % (run.stderr.strip() or run.stdout.strip())[-400:])
    return run.stdout


def percentile(sorted_values, p):
    return sorted_values[min(len(sorted_values) - 1, int(len(sorted_values) * p))] if sorted_values else 0


def latencies(prefix):
    """The transactions' latencies (microseconds) pgbench -l wrote, sorted;
    its files go."""
    values = []
    for name in glob.glob(prefix + ".*"):
        with open(name) as f:
            for line in f:
                parts = line.split()
                if len(parts) >= 3:
                    values.append(int(parts[2]))
        os.remove(name)
    values.sort()
    return values


def restart(program, root, threads, min_us, proc):
    """The server started again on the database pgbench built: its engine
    threads start from that."""
    proc.terminate()
    proc.wait(timeout=120)
    return start(program, root, threads, min_us)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bin", required=True, help="the dsadb binary")
    parser.add_argument("--threads", default="0,1,2,auto", help="--engine-threads settings to compare")
    parser.add_argument("--min-us", type=int, help="--engine-min-us (the server's default when not given)")
    parser.add_argument("--clients", default="1,4,16", help="pgbench client counts")
    parser.add_argument("--seconds", type=int, default=10, help="each run's length")
    parser.add_argument("--scale", type=int, default=2, help="pgbench -i -s")
    parser.add_argument("--workloads", default="point,range,mixed",
                        help="point, range, mixed, heavy, update, block, serial, tpcb")
    parser.add_argument("--protocol", default="prepared", choices=("prepared", "extended", "simple"),
                        help="pgbench -M")
    parser.add_argument("--pgbench", default=shutil.which("pgbench"), help="the pgbench binary")
    parser.add_argument("--json", help="the results as JSON lines here too")
    parser.add_argument("--slow-sync-us", type=int, default=0, help="each sync of the log this much slower")
    parser.add_argument("--preload", help="the library that slows the syncs (build/power-loss.so)")
    args = parser.parse_args()
    if args.slow_sync_us:
        SLOW["us"] = args.slow_sync_us
        SLOW["preload"] = os.path.abspath(args.preload or os.path.join(os.path.dirname(os.path.abspath(args.bin)),
                                                                       "power-loss.so"))
        if not os.path.exists(SLOW["preload"]):
            sys.exit("no %s: make build/power-loss.so" % SLOW["preload"])
    if not args.pgbench:
        sys.exit("pgbench not found: give --pgbench PATH")
    program = os.path.abspath(args.bin)
    settings = [t.strip() for t in args.threads.split(",") if t.strip()]
    counts = [int(n) for n in args.clients.split(",") if n.strip()]
    workloads = [w.strip() for w in args.workloads.split(",") if w.strip()]
    cores = os.cpu_count() or 1
    results = {}
    out = open(args.json, "a") if args.json else None
    print("cores here: %d; scale %d, %d s a run, %s protocol" % (cores, args.scale, args.seconds, args.protocol))
    for threads in settings:
        with tempfile.TemporaryDirectory() as root:
            proc, port = start(program, root, threads, args.min_us)
            try:
                pgbench(args.pgbench, port, ["-i", "-s", str(args.scale), "-q"])
                proc, port = restart(program, root, threads, args.min_us, proc)
                for workload in workloads:
                    if workload in SETUP:
                        script = os.path.join(root, workload + "-setup.sql")
                        with open(script, "w") as f:
                            f.write(SETUP[workload])
                        pgbench(args.pgbench, port, ["-n", "-f", script, "-t", "1", "-c", "1"])
                    if workload == "point":
                        mode = ["-S", "-M", args.protocol]
                    elif workload == "tpcb":
                        mode = ["-b", "tpcb-like", "-M", args.protocol]
                    else:
                        script = os.path.join(root, workload + ".sql")
                        with open(script, "w") as f:
                            f.write(SCRIPTS[workload])
                        mode = ["-f", script, "-M", args.protocol, "-D", "scale=%d" % args.scale]
                    for clients in counts:
                        jobs = max(1, min(clients, cores))
                        before = cpu_seconds(proc.pid)
                        prefix = os.path.join(root, "latencies")
                        text = pgbench(args.pgbench, port, mode + ["-c", str(clients), "-j", str(jobs), "-l",
                                                                   "--log-prefix", prefix], args.seconds)
                        used = cpu_seconds(proc.pid) - before
                        tps = float(re.search(r"tps = ([\d.]+)", text).group(1))
                        latency = re.search(r"latency average = ([\d.]+) ms", text)
                        each = latencies(prefix)
                        row = {"engine_threads": threads, "workload": workload, "clients": clients, "tps": tps,
                               "latency_ms": float(latency.group(1)) if latency else None,
                               "p50_ms": percentile(each, 0.5) / 1e3, "p99_ms": percentile(each, 0.99) / 1e3,
                               "server_cpu_us": used * 1e6 / max(1.0, tps * args.seconds)}
                        results[(threads, workload, clients)] = row
                        print("engine_threads %-5s %-6s clients %4d  tps %10.1f  latency %8.3f ms  p99 %8.3f ms  "
                              "server CPU %8.1f us/txn" % (threads, workload, clients, tps, row["latency_ms"] or 0,
                                                           row["p99_ms"], row["server_cpu_us"]))
                        if out:
                            out.write(json.dumps(row) + "\n")
            finally:
                proc.terminate()
                proc.wait(timeout=120)
    if out:
        out.close()
    for workload in workloads:
        print("\n%s: tps by client count (and against engine_threads %s):" % (workload, settings[0]))
        print("clients " + "".join("%18s" % ("engines " + t) for t in settings))
        for clients in counts:
            base = results[(settings[0], workload, clients)]["tps"]
            cells = []
            for t in settings:
                tps = results[(t, workload, clients)]["tps"]
                cells.append("%10.1f %5.2fx" % (tps, tps / base if base else 0))
            print("%7d " % clients + "".join("%18s" % c for c in cells))
        print("%s: p99 latency (ms) by client count:" % workload)
        print("clients " + "".join("%18s" % ("engines " + t) for t in settings))
        for clients in counts:
            print("%7d " % clients + "".join("%18.2f" % results[(t, workload, clients)]["p99_ms"] for t in settings))


if __name__ == "__main__":
    main()
