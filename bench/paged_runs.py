"""Durable runs (paged_runs) against replaying the tail and a resident store.

Seeds a table of --rows rows (an INTEGER key, a secondary and a unique
key), then runs --rounds commits of --batch random point updates in each
mode, and reports updates per second, the bytes the process sent to the
disk (/proc/self/io), the store's size, its size after a compaction, and
how long a reader takes to open it and how much it holds.

    python3 bench/paged_runs.py --module build/python/dsadb*.so
    python3 bench/paged_runs.py --module ... --rows 1000000 --rounds 1000 --batch 1000

Modes: runs (a paged writer, paged_runs on), tail (paged_runs off) and
resident (a resident live store, all rows in memory).
"""
import argparse
import importlib.util
import os
import random
import tempfile
import time


def written():
    with open("/proc/self/io") as f:
        for line in f:
            if line.startswith("write_bytes:"):
                return int(line.split()[1])
    return 0


def size(path):
    total = 0
    for root, _, files in os.walk(path):
        for name in files:
            total += os.path.getsize(os.path.join(root, name))
    return total


def seed(dsadb, path, rows):
    with dsadb.connect(live=path, memory_limit=1 << 30) as db:
        db.execute("SET paged_secondary = on")
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, a INT, b TEXT, u INT UNIQUE)")
        db.execute("CREATE INDEX t_a ON t(a)")
        db.execute("INSERT INTO t SELECT value, value % 97, 'a row of about sixty bytes of text: ' || "
                   f"CAST(value AS TEXT), value FROM generate_series(1, {rows})")
        db.vacuum_indexed()


def run(dsadb, args, mode):
    with tempfile.TemporaryDirectory() as work:
        path = os.path.join(work, "store")
        seed(dsadb, path, args.rows)
        rng = random.Random(1)
        budget = args.memory_limit << 20
        if mode == "resident":
            db = dsadb.connect(live=path, memory_limit=1 << 30)
        else:
            db = dsadb.connect(live=path, paged_write=True, memory_limit=budget)
            db.execute("SET paged_secondary = on")
            db.execute("SET paged_runs = " + ("on" if mode == "runs" else "off"))
        before = written()
        began = time.time()
        for i in range(args.rounds):
            keys = ",".join(str(rng.randint(1, args.rows)) for _ in range(args.batch))
            db.execute(f"UPDATE t SET a = a + 1, b = 'changed text of a similar length, round {i}' "
                       f"WHERE k IN ({keys})")
        rate = args.rounds * args.batch / (time.time() - began)
        stats = db.live_tail_stats if mode != "resident" else None
        db.close()
        sent = written() - before
        stored = size(path)
        began = time.time()
        options = dict(reader=True, memory_limit=budget) if mode != "resident" else dict(memory_limit=1 << 30)
        with dsadb.connect(live=path, **options) as reader:
            opened = time.time() - began
            held = reader.memory_stats["peak"]
        options = dict(paged_write=True) if mode != "resident" else {}
        with dsadb.connect(live=path, memory_limit=1 << 30, **options) as db:
            db.execute("VACUUM")
        compacted = size(path)
    runs = f"  runs {stats['runs']}, {stats['flushes']} flushes, {stats['merges']} merges" if stats else ""
    print(f"{mode:9} {rate:9,.0f} updates/s  wrote {sent / 1e6:7.1f} MB  store {stored / 1e6:7.1f} MB "
          f"({stored / compacted:.2f} of compacted)  reader opens in {opened * 1000:8.1f} ms "
          f"holding {held / 1e6:5.1f} MB{runs}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--module", required=True, help="the compiled dsadb Python module")
    parser.add_argument("--rows", type=int, default=200000)
    parser.add_argument("--rounds", type=int, default=400)
    parser.add_argument("--batch", type=int, default=500)
    parser.add_argument("--memory-limit", type=int, default=64, help="MiB for the paged writer and readers")
    parser.add_argument("--modes", default="runs,tail,resident")
    args = parser.parse_args()
    spec = importlib.util.spec_from_file_location("dsadb", args.module)
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    for mode in args.modes.split(","):
        run(dsadb, args, mode)


main()
