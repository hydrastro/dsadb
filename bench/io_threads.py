"""The server's I/O threads (--io-threads), measured with pgbench.

For each setting given (0: none, a number, or auto), a server starts on
a fresh database, pgbench builds its tables, and each client count runs
for the same time: tps, the mean latency pgbench reports, and the
server's CPU per transaction (all its threads together). The table that
ends the run gives each setting's tps beside the one without I/O
threads.

    python3 bench/io_threads.py --bin build/dsadb
    python3 bench/io_threads.py --bin build/dsadb --threads 0,1,3,auto \\
        --clients 1,8,32,128 --seconds 20 --mode select

Modes: select (pgbench -S, prepared), simple-update (-N) and tpcb (the
default script). pgbench comes from PATH, or --pgbench.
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


def start(program, root, threads, min_ready, spin):
    port = free_port()
    args = [program, "--database", os.path.join(root, "db"), "--serve", "--host", "127.0.0.1",
            "--port", str(port), "--no-socket", "--io-threads", threads]
    if min_ready:
        args += ["--io-min-ready", str(min_ready)]
    if spin is not None:
        args += ["--io-spin", str(spin)]
    proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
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


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bin", required=True, help="the dsadb binary")
    parser.add_argument("--threads", default="0,1,auto", help="--io-threads settings to compare")
    parser.add_argument("--min-ready", type=int, default=0, help="--io-min-ready (0: the server's default)")
    parser.add_argument("--spin", type=int, help="--io-spin (the server's default when not given)")
    parser.add_argument("--clients", default="1,4,16,64", help="pgbench client counts")
    parser.add_argument("--seconds", type=int, default=10, help="each run's length")
    parser.add_argument("--scale", type=int, default=10, help="pgbench -i -s")
    parser.add_argument("--mode", choices=("select", "simple-update", "tpcb"), default="select")
    parser.add_argument("--pgbench", default=shutil.which("pgbench"), help="the pgbench binary")
    parser.add_argument("--json", help="the results as JSON lines here too")
    args = parser.parse_args()
    if not args.pgbench:
        sys.exit("pgbench not found: give --pgbench PATH")
    program = os.path.abspath(args.bin)
    settings = [t.strip() for t in args.threads.split(",") if t.strip()]
    counts = [int(n) for n in args.clients.split(",") if n.strip()]
    mode = {"select": ["-S", "-M", "prepared"], "simple-update": ["-N", "-M", "prepared"],
            "tpcb": ["-M", "prepared"]}[args.mode]
    cores = os.cpu_count() or 1
    results = {}
    out = open(args.json, "a") if args.json else None
    print("cores here: %d; mode %s, scale %d, %d s a run" % (cores, args.mode, args.scale, args.seconds))
    for threads in settings:
        with tempfile.TemporaryDirectory() as root:
            proc, port = start(program, root, threads, args.min_ready, args.spin)
            try:
                pgbench(args.pgbench, port, ["-i", "-s", str(args.scale), "-q"])
                for clients in counts:
                    jobs = max(1, min(clients, cores))
                    before = cpu_seconds(proc.pid)
                    text = pgbench(args.pgbench, port, mode + ["-c", str(clients), "-j", str(jobs)], args.seconds)
                    used = cpu_seconds(proc.pid) - before
                    tps = float(re.search(r"tps = ([\d.]+)", text).group(1))
                    latency = re.search(r"latency average = ([\d.]+) ms", text)
                    row = {"io_threads": threads, "clients": clients, "tps": tps,
                           "latency_ms": float(latency.group(1)) if latency else None,
                           "server_cpu_us": used * 1e6 / max(1.0, tps * args.seconds), "mode": args.mode}
                    results[(threads, clients)] = row
                    print("io_threads %-5s clients %4d  tps %10.0f  latency %7.3f ms  server CPU %6.1f us/txn"
                          % (threads, clients, tps, row["latency_ms"] or 0, row["server_cpu_us"]))
                    if out:
                        out.write(json.dumps(row) + "\n")
            finally:
                proc.terminate()
                proc.wait(timeout=60)
    if out:
        out.close()
    print("\ntps by client count (and against io_threads %s):" % settings[0])
    print("clients " + "".join("%16s" % ("io " + t) for t in settings))
    for clients in counts:
        base = results[(settings[0], clients)]["tps"]
        cells = []
        for t in settings:
            tps = results[(t, clients)]["tps"]
            cells.append("%9.0f %5.2fx" % (tps, tps / base if base else 0))
        print("%7d " % clients + "".join("%16s" % c for c in cells))


if __name__ == "__main__":
    main()
