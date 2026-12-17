#!/usr/bin/env python3
"""Fixed-work, process-isolated embedded and server benchmark."""
import argparse
from concurrent.futures import ProcessPoolExecutor
from contextlib import ExitStack, closing, contextmanager
import csv
import json
import math
import multiprocessing as mp
import os
from pathlib import Path
import platform
import random
import resource
import sqlite3
import subprocess
import sys
import tempfile
import time
import uuid

from compare import DsaDb, connect, native_module, open_native
from parallel_report import write_report

READS = ("point", "miss", "hot", "range", "scan", "groups", "distinct", "topn")
WRITES = ("hot_update", "rollback", "mixed")
STATEMENT_MODES = {
    "dsadb": "embedded prepared",
    "dsadb-tcp": "unnamed parameterized",
    "sqlite": "sqlite3 cached",
    "postgres": "named prepared for bound statements",
    "mariadb": "text",
}
clock = time.perf_counter_ns


def session(stack, engine, cfg, writable=False):
    if engine == "dsadb":
        native = native_module()
        if native is not None:
            if writable:
                handle = open_native(native, live_path=cfg["live"], memory_limit=cfg["memory_limit"])
            else:
                handle = open_native(native, snapshot=cfg["snapshot"])
        elif writable:
            handle = DsaDb(cfg["lib"], live_path=cfg["live"], memory_limit=cfg["memory_limit"])
        else:
            handle = DsaDb(cfg["lib"], snapshot=cfg["snapshot"])
        db = stack.enter_context(closing(handle))
        return db.execute, cfg["version"]
    if engine == "sqlite":
        uri = Path(cfg["sqlite"]).resolve().as_uri() + ("?mode=rw" if writable else "?mode=ro")
        db = stack.enter_context(closing(sqlite3.connect(uri, uri=True, isolation_level=None, timeout=60)))
        return lambda sql, params=(): db.execute(sql, params).fetchall(), sqlite3.sqlite_version
    execute, _, version = connect(stack, engine, cfg.get("lib"))
    return execute, version


def payload_sum(last):
    cycles, tail = divmod(last, 97)
    return cycles * (96 * 97 // 2) + tail * (tail + 1) // 2


def cases(kind, n, table, seed, total):
    rng = random.Random(seed)
    if kind in ("groups", "distinct"):
        groups = range(97) if n >= 97 else range(1, n + 1)
        grouped = [(n // 97 + int(0 < k <= n % 97),) for k in groups]
        distinct = [(k,) for k in groups]
    if kind == "topn":
        top = []
        for residue in range(min(n, 96), -1, -1):
            ids = range(residue or 97, n + 1, 97)
            top.extend((key,) for key in ids[:10 - len(top)])
            if len(top) == 10:
                break
    for op in range(total):
        key = rng.randint(1, n)
        if kind == "hot":
            key = rng.randint(1, min(16, n))
        if kind == "miss":
            key += n
        if kind in ("point", "miss", "hot") or (kind == "mixed" and op % 5):
            yield f"SELECT v FROM {table} WHERE id=?", (key,), [] if key > n else [(key % 97,)]
        elif kind == "range":
            end = min(n, key+63)
            yield f"SELECT SUM(v) FROM {table} WHERE id BETWEEN ? AND ?", (key, end), [(payload_sum(end) - payload_sum(key - 1),)]
        elif kind == "scan":
            yield f"SELECT SUM(v) FROM {table}", (), [(payload_sum(n),)]
        elif kind == "groups":
            yield f"SELECT COUNT(*) FROM {table} GROUP BY v ORDER BY v", (), grouped
        elif kind == "distinct":
            yield f"SELECT DISTINCT v FROM {table} ORDER BY v", (), distinct
        elif kind == "topn":
            yield f"SELECT id FROM {table} ORDER BY v DESC,id LIMIT 10", (), top
        else:
            yield f"UPDATE {table} SET ticks=ticks+1 WHERE id=1", (), []


def init_worker(barrier):
    global start_gate
    start_gate = barrier


def worker(engine, cfg, kind, trace):
    try:
        with ExitStack() as stack:
            t = clock()
            execute, version = session(stack, engine, cfg, kind in WRITES)
            opened = clock() - t
            # Warm the connection and the statement without changing committed data.
            sql, params, expected = trace[0]
            if sql.startswith("UPDATE"):
                execute("BEGIN")
                execute(sql, params)
                execute("ROLLBACK")
            elif execute(sql, params) != expected:
                raise ValueError("warmup result mismatch")
            latencies = []
            start_gate.wait(timeout=180)
            cpu = time.process_time_ns()
            start = clock()
            for sql, params, expected in trace:
                t = clock()
                if kind == "rollback":
                    execute("BEGIN")
                actual = execute(sql, params)
                if kind == "rollback":
                    execute("ROLLBACK")
                latencies.append(clock() - t)
                if actual != expected:
                    raise ValueError(f"{engine} result mismatch for {sql}")
            end = clock()
            rss = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
            if sys.platform == "darwin":
                rss //= 1024  # Darwin reports bytes; Linux already gives KiB.
            return start, end, opened, latencies, rss, version, time.process_time_ns()-cpu
    except BaseException:
        start_gate.abort()
        raise


def percentile(values, p):
    return values[math.ceil(len(values)*p/100)-1]


def measure(args, cfg, engine, table, kind, workers, repeat):
    trace = list(cases(kind, args.rows, table, args.seed + repeat, args.operations))
    ctx = mp.get_context("spawn")
    gate = ctx.Barrier(workers)
    with ProcessPoolExecutor(workers, mp_context=ctx, initializer=init_worker, initargs=(gate,)) as pool:
        futures = [pool.submit(worker, engine, cfg, kind, trace[i::workers]) for i in range(workers)]
        data = [f.result() for f in futures]
    elapsed = (max(d[1] for d in data)-min(d[0] for d in data))/1e9
    samples = sorted(t for d in data for t in d[3])
    return dict(engine=engine, version=data[0][5], statement_mode=STATEMENT_MODES[engine],
                workload=kind, workers=workers, repeat=repeat+1,
                rows=args.rows, operations=len(samples), seed=args.seed+repeat, seconds=elapsed,
                ops_s=len(samples)/elapsed, p50_us=percentile(samples,50)/1000,
                p95_us=percentile(samples,95)/1000, p99_us=percentile(samples,99)/1000,
                client_cpu_seconds=sum(d[6] for d in data)/1e9,
                max_open_ms=max(d[2] for d in data)/1e6, max_client_rss_kib=max(d[4] for d in data))


@contextmanager
def benchmark_table(admin, table, schema, rows):
    """Own exactly this run's generated table, including on setup error."""
    admin(schema)
    try:
        admin("BEGIN")
        for first in range(1, rows + 1, 500):
            values = ",".join(f"({i},{i%97},0)" for i in range(first, min(first + 500, rows + 1)))
            admin(f"INSERT INTO {table} VALUES " + values)
        admin("COMMIT")
        yield
    except BaseException:
        # A failed load can leave the connection inside an aborted
        # transaction. Roll it back before the cleanup DROP. Cleanup
        # failures must not hide the original workload/setup failure.
        try:
            admin("ROLLBACK")
        except Exception:
            pass
        try:
            admin(f"DROP TABLE {table}")
        except Exception:
            print(f"Benchmark cleanup could not remove {table}", file=sys.stderr)
        raise
    else:
        admin(f"DROP TABLE {table}")


def run_engine(args, folder, engine, output):
    table = "parallel_" + uuid.uuid4().hex[:16]
    cfg = dict(lib=args.library, snapshot=str(folder/"data.snap"), sqlite=str(folder/"data.sqlite"))
    schema = f"CREATE TABLE {table}(id INTEGER PRIMARY KEY,v INTEGER NOT NULL,ticks INTEGER NOT NULL)"
    with ExitStack() as stack:
        admin = None
        if engine == "dsadb":
            cfg["version"] = subprocess.check_output([args.binary, "--version"], text=True).strip()
            cfg["memory_limit"] = max(16777216, args.rows*1024)
            cfg["live"] = str(folder / "live")
            setup = [args.binary, "--memory-limit", str(cfg["memory_limit"])]
            if 1 in args.workers and any(w in WRITES for w in args.workloads):
                setup.extend(["--database", cfg["live"]])
            if any(w in READS for w in args.workloads):
                setup.extend(["--save", cfg["snapshot"]])
            subprocess.run([*setup, "-e",
                            schema + f";INSERT INTO {table} SELECT value,value%97,0 FROM generate_series(1,{args.rows})"],
                           check=True, stdout=subprocess.DEVNULL)

            def admin(sql):
                # Release the live directory lock before the timed worker opens it.
                with ExitStack() as control:
                    execute, _ = session(control, engine, cfg, writable=True)
                    return execute(sql)
        else:
            if engine == "sqlite":
                with closing(sqlite3.connect(cfg["sqlite"])) as db:
                    db.execute("PRAGMA journal_mode=WAL")
            admin, _ = session(stack, engine, cfg, True)
            stack.enter_context(benchmark_table(admin, table,
                                schema + (" ENGINE=InnoDB" if engine == "mariadb" else ""), args.rows))
        for kind in args.workloads:
            for workers in args.workers:
                if engine == "dsadb" and kind in WRITES and workers != 1:
                    print(f"Skipping dsadb {kind} with {workers} workers: live directories support one writer.")
                    continue
                for repeat in range(args.repeat):
                    if kind in WRITES:
                        admin(f"UPDATE {table} SET ticks=0 WHERE id=1")
                    row = measure(args, cfg, engine, table, kind, workers, repeat)
                    if engine == "dsadb":
                        row["mode"] = "live" if kind in WRITES else "paged snapshot"
                        row["adapter"] = "dsadb module" if native_module() else "ctypes"
                    else:
                        row["mode"] = "WAL file" if engine == "sqlite" else "client/server"
                        if engine == "dsadb-tcp":
                            row["mode"] = "TCP client/server"
                            row["adapter"] = "psycopg"
                    if kind in WRITES:
                        expected = {"rollback":0, "mixed":(args.operations+4)//5,
                                    "hot_update":args.operations}[kind]
                        if admin(f"SELECT ticks FROM {table} WHERE id=1") != [(expected,)]:
                            raise ValueError("committed counter mismatch")
                    output.write(json.dumps(row)+"\n")
                    output.flush()
                    print(engine, kind, workers, round(row["ops_s"]), "ops/s", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engines", nargs="+", choices=("dsadb","dsadb-tcp","sqlite","postgres","mariadb"), default=["dsadb","sqlite"])
    parser.add_argument("--workloads", nargs="+", choices=READS+WRITES, default=READS)
    parser.add_argument("--workers", nargs="+", type=int, default=[1,2,4])
    parser.add_argument("--rows", type=int, default=10000)
    parser.add_argument("--operations", type=int, default=120)
    parser.add_argument("--repeat", type=int, default=2)
    parser.add_argument("--seed", type=int, default=2023)
    parser.add_argument("--library", default=os.environ.get("DSADB_LIB","build/libdsadb.so"))
    parser.add_argument("--binary", default=os.environ.get("DSADB_BIN","build/dsadb"))
    parser.add_argument("--results", type=Path, default=Path(os.environ.get("DSADB_BENCH_RESULTS", "bench/results")))
    parser.add_argument("--data-dir", type=Path, default=os.environ.get("DSADB_BENCH_DATA"))
    args = parser.parse_args()
    if not (1 <= args.rows <= 1000000 and args.repeat > 0 and min(args.workers)>0 and max(args.workers)<=args.operations):
        parser.error("rows 1..1000000; positive repeats; 1 <= workers <= operations")
    if set(args.engines) == {"dsadb"} and all(w in WRITES for w in args.workloads) and 1 not in args.workers:
        parser.error("DSADB live writes require a single worker; include 1 in --workers")
    if "dsadb-tcp" in args.engines and not os.environ.get("DSADB_TCP_DSN"):
        parser.error("dsadb-tcp needs DSADB_TCP_DSN for a dedicated benchmark server")
    # The setup shell keeps the private servers alive around the benchmark.
    # Its child receives their sockets and writes to the run selected here.
    inherited = os.environ.get("DSADB_SCALING_RUN")
    if inherited:
        out = Path(inherited)
    else:
        args.results.mkdir(parents=True, exist_ok=True)
        out = Path(tempfile.mkdtemp(prefix="parallel-", dir=args.results)).resolve()
        print("Results:", out, flush=True)
    servers = sorted(set(args.engines) & {"postgres", "mariadb"})
    if not inherited and servers and os.environ.get("DSADB_SETUP_LOCAL_SERVERS") == "1":
        selector = "both" if len(servers) == 2 else servers[0]
        env = dict(os.environ, BENCH_MODE="scaling", results=str(out), DSADB_SCALING_RUN=str(out),
                   DSADB_BENCH_DATA=str(args.data_dir or tempfile.gettempdir()))
        script = Path(__file__).resolve()
        cmd = ["bash", str(script.with_name("servers.sh")), selector, sys.executable, str(script), *sys.argv[1:]]
        result = subprocess.run(cmd, env=env)
        if result.returncode:
            (out/"FAILED").touch()
            raise SystemExit(result.returncode if result.returncode > 0 else 128 - result.returncode)
        return
    host = {key: value for key, value in platform.uname()._asdict().items() if key != "node"}
    (out/"run.json").write_text(json.dumps(dict(arguments=vars(args), host=host,
        sqlite=sqlite3.sqlite_version, python=platform.python_version()), default=str,indent=2))
    if args.data_dir:
        args.data_dir.mkdir(parents=True, exist_ok=True)
    with (out/"runs.jsonl").open("w") as log:
        try:
            with tempfile.TemporaryDirectory(dir=args.data_dir) as work:
                for engine in args.engines:
                    run_engine(args, Path(work), engine, log)
        except (Exception, KeyboardInterrupt):
            log.flush()
            (out/"FAILED").touch()
            write_report(out, complete=False)
            print("Partial report:", (out/"index.html").resolve(), flush=True)
            raise
    records = [json.loads(line) for line in (out/"runs.jsonl").read_text().splitlines()]
    with (out/"summary.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(dict.fromkeys(key for row in records for key in row)))
        writer.writeheader()
        writer.writerows(records)
    write_report(out, complete=True)
    (out/"COMPLETE").touch()
    print("Report:", (out/"index.html").resolve(), flush=True)


if __name__ == "__main__":
    main()
