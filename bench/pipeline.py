"""Pipelined clients: point reads and writes over PostgreSQL's protocol,
one statement per round trip against a pipeline of them, here and on
PostgreSQL.

A server starts on a fresh database (and a PostgreSQL server is used
when --pg gives its connection), both get the same table of --rows keys
with a text value, and pgbench runs each workload at each pipeline depth
and client count for the same time. Depth 1 sends a statement and waits
for its answer; depth N sends N statements between \\startpipeline and
\\endpipeline, one Sync for all of them, so they are one round trip and
one implicit transaction (one commit for N writes). The table gives the
statements a second and their gain over depth 1.

    python3 bench/pipeline.py --bin build/dsadb
    python3 bench/pipeline.py --bin build/dsadb --pg "host=/tmp port=5432 user=postgres dbname=postgres" \\
        --depths 1,4,16,64 --clients 1,8 --seconds 10

Workloads:
  get     a prepared point read of a random key
  put     a prepared upsert of a random key (durable commits on both)
  mixed   each statement a read four times in five, else an upsert
pgbench (14 or later, for pipelines) comes from PATH, or --pgbench.
"""
import argparse
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

GET = "SELECT v FROM bench_kv WHERE k = :k{i};"
PUT = "INSERT INTO bench_kv VALUES (:k{i}, 'v' || :k{i}) ON CONFLICT (k) DO UPDATE SET v = excluded.v;"


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start(program, root):
    port = free_port()
    args = [program, "--database", os.path.join(root, "db"), "--serve", "--host", "127.0.0.1",
            "--port", str(port), "--no-socket"]
    proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    for _ in range(400):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return proc, ["-h", "127.0.0.1", "-p", str(port), "-U", "dsadb", "dsadb"]
        except OSError:
            time.sleep(0.05)
    proc.kill()
    raise RuntimeError("the server did not start")


def conninfo_args(conninfo):
    """pgbench's and psql's options from key=value pairs."""
    pairs = dict(item.split("=", 1) for item in conninfo.split())
    args = []
    for key, flag in (("host", "-h"), ("port", "-p"), ("user", "-U")):
        if key in pairs:
            args += [flag, pairs[key]]
    return args + [pairs.get("dbname", "postgres")]


def run(command, connection):
    done = subprocess.run(command + connection, capture_output=True, text=True, stdin=subprocess.DEVNULL)
    if done.returncode != 0:
        raise RuntimeError("%s failed: %s" % (os.path.basename(command[0]),
                                              (done.stderr.strip() or done.stdout.strip())[-400:]))
    return done.stdout


def load(psql, connection, rows):
    run([psql, "-X", "-q", "-v", "ON_ERROR_STOP=1", "-c",
         "DROP TABLE IF EXISTS bench_kv; CREATE TABLE bench_kv (k INTEGER PRIMARY KEY, v TEXT); "
         "INSERT INTO bench_kv SELECT g, 'v' || g FROM generate_series(1, %d) AS g(g);" % rows], connection)


def script(workload, depth, rows):
    """depth statements on random keys; mixed draws each one: a read
    four times in five, else an upsert."""
    lines = []
    for i in range(depth):
        lines.append("\\set k%d random(1, %d)" % (i, rows))
        if workload == "mixed":
            lines.append("\\set r%d random(1, 5)" % i)
    if depth > 1:
        lines.append("\\startpipeline")
    for i in range(depth):
        if workload == "mixed":
            lines += ["\\if :r%d = 5" % i, PUT.format(i=i), "\\else", GET.format(i=i), "\\endif"]
        else:
            lines.append((GET if workload == "get" else PUT).format(i=i))
    if depth > 1:
        lines.append("\\endpipeline")
    return "\n".join(lines) + "\n"


def measure(pgbench, connection, root, workload, depth, clients, rows, seconds, cores):
    path = os.path.join(root, "%s-%d.sql" % (workload, depth))
    with open(path, "w") as f:
        f.write(script(workload, depth, rows))
    jobs = max(1, min(clients, cores))
    text = run([pgbench, "-n", "-M", "prepared", "-f", path, "-c", str(clients), "-j", str(jobs),
                "-T", str(seconds)], connection)
    tps = float(re.search(r"tps = ([\d.]+)", text).group(1))
    latency = re.search(r"latency average = ([\d.]+) ms", text)
    return tps * depth, float(latency.group(1)) if latency else None


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bin", required=True, help="the dsadb binary")
    parser.add_argument("--pg", help="a PostgreSQL server's connection (key=value pairs) to compare with")
    parser.add_argument("--depths", default="1,4,16,64", help="statements a pipeline")
    parser.add_argument("--clients", default="1,8", help="pgbench client counts")
    parser.add_argument("--workloads", default="get,put,mixed", help="get, put, mixed")
    parser.add_argument("--rows", type=int, default=100000, help="keys in the table")
    parser.add_argument("--seconds", type=int, default=5, help="each run's length")
    parser.add_argument("--pgbench", default=shutil.which("pgbench"), help="the pgbench binary")
    parser.add_argument("--psql", default=shutil.which("psql"), help="the psql binary, to load the table")
    parser.add_argument("--json", help="the results as JSON lines here too")
    args = parser.parse_args()
    if not args.pgbench or not args.psql:
        sys.exit("pgbench and psql are needed: give --pgbench PATH and --psql PATH")
    depths = [int(n) for n in args.depths.split(",") if n.strip()]
    counts = [int(n) for n in args.clients.split(",") if n.strip()]
    workloads = [w.strip() for w in args.workloads.split(",") if w.strip()]
    cores = os.cpu_count() or 1
    out = open(args.json, "a") if args.json else None
    results = {}
    print("cores here: %d; %d keys, %d s a run" % (cores, args.rows, args.seconds))
    with tempfile.TemporaryDirectory() as root:
        proc, connection = start(os.path.abspath(args.bin), root)
        servers = [("dsadb", connection)]
        if args.pg:
            servers.append(("postgres", conninfo_args(args.pg)))
        try:
            for server, conn in servers:
                load(args.psql, conn, args.rows)
                for workload in workloads:
                    for clients in counts:
                        for depth in depths:
                            ops, latency = measure(args.pgbench, conn, root, workload, depth, clients, args.rows,
                                                   args.seconds, cores)
                            row = {"server": server, "workload": workload, "clients": clients, "depth": depth,
                                   "statements_per_s": ops, "latency_ms": latency}
                            results[(server, workload, clients, depth)] = row
                            print("%-8s %-5s clients %3d depth %3d  %11.0f statements/s  %8.3f ms a pipeline"
                                  % (server, workload, clients, depth, ops, latency or 0), flush=True)
                            if out:
                                out.write(json.dumps(row) + "\n")
                if server == "postgres":
                    run([args.psql, "-X", "-q", "-c", "DROP TABLE bench_kv"], conn)
        finally:
            proc.terminate()
            proc.wait(timeout=120)
    if out:
        out.close()
    names = [name for name, _ in servers]
    for workload in workloads:
        print("\n%s: statements a second (gain over depth 1)" % workload)
        print("clients depth " + "".join("%24s" % name for name in names) +
              ("%12s" % "dsadb/pg" if len(names) > 1 else ""))
        for clients in counts:
            for depth in depths:
                cells = []
                for name in names:
                    ops = results[(name, workload, clients, depth)]["statements_per_s"]
                    base = results[(name, workload, clients, depths[0])]["statements_per_s"]
                    cells.append("%14.0f %7.2fx" % (ops, ops / base if base else 0))
                ratio = ""
                if len(names) > 1:
                    pg = results[("postgres", workload, clients, depth)]["statements_per_s"]
                    ratio = "%11.2fx" % (results[("dsadb", workload, clients, depth)]["statements_per_s"] / pg
                                         if pg else 0)
                print("%7d %5d " % (clients, depth) + "".join("%24s" % c for c in cells) + ratio)


if __name__ == "__main__":
    main()
