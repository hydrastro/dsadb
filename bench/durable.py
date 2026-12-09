"""One local client, fully acknowledged commits, exact row verification on reopen."""
import argparse
from contextlib import ExitStack
from pathlib import Path
import json
import math
import platform
import random
import secrets
import tempfile
import time

from compare import connect


def settings(execute, engine):
    if engine == "dsadb":
        return {"storage": "live WAL"}
    if engine == "sqlite":
        journal = execute("PRAGMA journal_mode=WAL")[0][0]
        execute("PRAGMA synchronous=FULL")
        sync = execute("PRAGMA synchronous")[0][0]
        if journal.lower() != "wal" or sync != 2:
            raise RuntimeError("SQLite needs WAL and synchronous=FULL")
        return {"journal_mode": journal, "synchronous": sync}
    if engine == "postgres":
        config = {k: execute("SHOW " + k)[0][0] for k in
                  ("fsync", "synchronous_commit", "full_page_writes", "synchronous_standby_names")}
        if any(config[k] != "on" for k in ("fsync", "synchronous_commit", "full_page_writes")) or config["synchronous_standby_names"]:
            raise RuntimeError(f"expected synchronous local PostgreSQL commits: {config}")
        return config
    flush, binlog, sync = execute(
        "SELECT @@GLOBAL.innodb_flush_log_at_trx_commit,@@GLOBAL.log_bin,@@GLOBAL.sync_binlog")[0]
    if flush != 1 or (binlog and sync != 1):
        raise RuntimeError(f"InnoDB flush={flush}, binlog={binlog}, sync_binlog={sync}")
    return {"storage_engine": "InnoDB", "innodb_flush_log_at_trx_commit": flush,
            "log_bin": binlog, "sync_binlog": sync}


def quantiles(samples):
    ordered = sorted(samples)
    return {f"p{p}_us": ordered[math.ceil(p * len(ordered) / 100) - 1] / 1000 for p in (50, 95, 99)}


def run(args, batch, repeat, directory):
    engine = args.engine
    path = directory / "store"
    table = "dsadb_write_" + secrets.token_hex(8)
    insert = f"INSERT INTO {table}(id,payload) VALUES(?,?)"
    storage = " ENGINE=InnoDB" if engine == "mariadb" else ""
    rng = random.Random(args.seed + repeat)
    keys = list(range(args.rows))
    rng.shuffle(keys)
    warm = [(k, 0) for k in range(-args.warmup_rows, 0)]
    rows = [(k, (7919 * k + 17) % 65521) for k in keys]
    with ExitStack() as stack:
        execute, mode, version = connect(stack, engine, args.library, path)
        config = settings(execute, engine)
        execute(f"CREATE TABLE {table}(id INTEGER PRIMARY KEY,payload INTEGER NOT NULL){storage}")
        def commits(data, measure):
            txn, commit = [], []
            started = time.perf_counter_ns()
            for i in range(0, len(data), batch):
                begin = time.perf_counter_ns()
                execute("BEGIN")
                for j in range(i, i + batch):
                    execute(insert, data[j])
                before_commit = time.perf_counter_ns()
                execute("COMMIT")
                end = time.perf_counter_ns()
                if measure:
                    txn.append(end - begin)
                    commit.append(end - before_commit)
            return txn, commit, (time.perf_counter_ns() - started) / 1e9
        commits(warm, False)
        txn, ack, elapsed = commits(rows, True)
    with ExitStack() as stack:
        execute, _, _ = connect(stack, engine, args.library, path)
        expected = sorted(warm + rows)
        for field, column in enumerate(("id", "payload")):
            result = execute(f"SELECT {column} FROM {table} ORDER BY id")
            if result != [(row[field],) for row in expected]:
                raise RuntimeError(f"{engine} {column} mismatch after reopening")
        execute(f"DROP TABLE {table}")
    return dict(engine=engine, version=version, mode=mode, settings=config, repeat=repeat+1,
                workload="durable_insert", batch_rows=batch, committed_transactions=len(txn),
                verified_rows=len(expected), measured_rows=args.rows, warmup_rows=args.warmup_rows,
                seed=args.seed + repeat, elapsed_seconds=elapsed, rows_per_second=args.rows/elapsed,
                commits_per_second=len(txn)/elapsed, transaction=quantiles(txn), commit_ack=quantiles(ack),
                platform=platform.platform(), python=platform.python_version())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("engine", choices=("dsadb", "sqlite", "postgres", "mariadb"))
    parser.add_argument("--data-dir", type=Path, required=True)
    parser.add_argument("--library", default=Path(__file__).resolve().parents[1] / "build/libdsadb.so")
    parser.add_argument("--rows", type=int, default=2000)
    parser.add_argument("--warmup-rows", type=int, default=100)
    parser.add_argument("--batch-sizes", type=int, nargs="+", default=[1, 10, 100])
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--seed", type=int, default=2023)
    args = parser.parse_args()
    if not 1 <= args.rows <= 65535 or not 0 <= args.warmup_rows <= 65535 or args.repeat < 1:
        parser.error("rows must be 1..65535, warmup-rows 0..65535, repeat positive")
    if any(b <= 0 or args.rows % b or args.warmup_rows % b for b in args.batch_sizes):
        parser.error("each positive batch size must divide rows and warmup-rows")
    args.data_dir.mkdir(parents=True, exist_ok=True)
    for repeat in range(args.repeat):
        for batch in args.batch_sizes:
            with tempfile.TemporaryDirectory(dir=args.data_dir) as work:
                print(json.dumps(run(args, batch, repeat, Path(work))), flush=True)


if __name__ == "__main__":
    main()
