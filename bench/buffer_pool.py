"""Data larger than memory: DSA DB's buffer pool against SQLite's page cache.

Loads a table several times larger than the memory DSA DB may use, then
times a full scan, random point lookups and random updates. SQLite gets a
page cache of the same size as DSA DB's buffer pool (PRAGMA cache_size) on
a file in the same directory.

usage: python3 bench/buffer_pool.py MODULE [--rows N] [--width BYTES]
           [--memory MB] [--pool MB] [--lookups N] [--dir DIR]
"""
import argparse
import importlib.util
import os
import random
import shutil
import sqlite3
import statistics
import tempfile
import time


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def timed(fn):
    t0 = time.perf_counter()
    result = fn()
    return time.perf_counter() - t0, result


def latencies(fn, keys):
    out = []
    for k in keys:
        t0 = time.perf_counter()
        fn(k)
        out.append((time.perf_counter() - t0) * 1e6)
    out.sort()
    return statistics.median(out), out[int(len(out) * 0.95)]


def run_dsadb(dsadb, args, directory):
    db = dsadb.connect(live=os.path.join(directory, "dsadb"), memory_limit=args.memory * 1024 * 1024,
                       buffer_pool=args.pool * 1024 * 1024)
    db.execute("CREATE TABLE items(id INT PRIMARY KEY, grp INT, payload TEXT)")
    batch = 20000

    def load():
        for lo in range(1, args.rows + 1, batch):
            db.execute("INSERT INTO items SELECT value, value % 100, repeat('x', ?) FROM generate_series(?, ?)",
                       (args.width, lo, min(lo + batch - 1, args.rows)))
    load_s, _ = timed(load)
    scan_s, scan = timed(lambda: db.execute("SELECT count(*), sum(grp), sum(length(payload)) FROM items"))
    rng = random.Random(1)
    keys = [rng.randrange(1, args.rows + 1) for _ in range(args.lookups)]
    point = latencies(lambda k: db.execute("SELECT grp, length(payload) FROM items WHERE id = ?", (k,)), keys)
    hot = [rng.randrange(1, args.rows // 100 + 2) for _ in range(args.lookups)]
    hot_point = latencies(lambda k: db.execute("SELECT grp, length(payload) FROM items WHERE id = ?", (k,)), hot)
    update = latencies(lambda k: db.execute("UPDATE items SET grp = grp + 1 WHERE id = ?", (k,)),
                       keys[: args.lookups // 4])
    stats = db.execute("SELECT memory_used, evicted_rows, hits, reads, writes FROM dsadb_buffer_pool")[0]
    return {"load_s": load_s, "scan_s": scan_s, "scan": scan[0], "point": point, "hot_point": hot_point,
            "update": update, "stats": stats}


def run_sqlite(args, directory):
    db = sqlite3.connect(os.path.join(directory, "sqlite.db"), isolation_level=None)
    db.execute("PRAGMA journal_mode=WAL")
    db.execute("PRAGMA synchronous=FULL")
    db.execute("PRAGMA cache_size=-%d" % (args.pool * 1024))
    db.execute("CREATE TABLE items(id INTEGER PRIMARY KEY, grp INT, payload TEXT)")
    batch = 20000

    def load():
        for lo in range(1, args.rows + 1, batch):
            db.execute("WITH RECURSIVE s(v) AS (SELECT ? UNION ALL SELECT v + 1 FROM s WHERE v < ?) "
                       "INSERT INTO items SELECT v, v % 100, substr(printf('%.*c', ?, 'x'), 1, ?) FROM s",
                       (lo, min(lo + batch - 1, args.rows), args.width, args.width))
    load_s, _ = timed(load)
    scan_s, scan = timed(lambda: db.execute("SELECT count(*), sum(grp), sum(length(payload)) FROM items").fetchall())
    rng = random.Random(1)
    keys = [rng.randrange(1, args.rows + 1) for _ in range(args.lookups)]
    point = latencies(lambda k: db.execute("SELECT grp, length(payload) FROM items WHERE id = ?", (k,)).fetchall(),
                      keys)
    hot = [rng.randrange(1, args.rows // 100 + 2) for _ in range(args.lookups)]
    hot_point = latencies(lambda k: db.execute("SELECT grp, length(payload) FROM items WHERE id = ?",
                                               (k,)).fetchall(), hot)
    update = latencies(lambda k: db.execute("UPDATE items SET grp = grp + 1 WHERE id = ?", (k,)),
                       keys[: args.lookups // 4])
    return {"load_s": load_s, "scan_s": scan_s, "scan": scan[0], "point": point, "hot_point": hot_point,
            "update": update}


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("module")
    parser.add_argument("--rows", type=int, default=1000000)
    parser.add_argument("--width", type=int, default=300)
    parser.add_argument("--memory", type=int, default=96, help="DSA DB's memory_limit, MB")
    parser.add_argument("--pool", type=int, default=16, help="buffer pool and SQLite cache, MB")
    parser.add_argument("--lookups", type=int, default=20000)
    parser.add_argument("--dir", default=None)
    args = parser.parse_args()
    dsadb = load_module(args.module)
    directory = tempfile.mkdtemp(prefix="dsadb-pool-bench-", dir=args.dir)
    try:
        ours = run_dsadb(dsadb, args, directory)
        theirs = run_sqlite(args, directory)
    finally:
        shutil.rmtree(directory, ignore_errors=True)
    data_mb = args.rows * (args.width + 16) / 1024 / 1024
    print("rows %d of %d bytes (about %d MB of data); DSA DB memory_limit %d MB, buffer pool %d MB; "
          "SQLite cache %d MB" % (args.rows, args.width, data_mb, args.memory, args.pool, args.pool))
    print("DSA DB memory used %.1f MB, rows evicted %d, pool hits %d, reads %d, writes %d" % (
        ours["stats"][0] / 1024 / 1024, ours["stats"][1], ours["stats"][2], ours["stats"][3], ours["stats"][4]))
    print("%-34s %14s %14s %8s" % ("", "DSA DB", "SQLite", "ratio"))
    rows = [("load (s)", ours["load_s"], theirs["load_s"]),
            ("full scan (s)", ours["scan_s"], theirs["scan_s"]),
            ("random point lookup p50 (us)", ours["point"][0], theirs["point"][0]),
            ("random point lookup p95 (us)", ours["point"][1], theirs["point"][1]),
            ("hot 1% point lookup p50 (us)", ours["hot_point"][0], theirs["hot_point"][0]),
            ("random durable update p50 (us)", ours["update"][0], theirs["update"][0])]
    for name, a, b in rows:
        print("%-34s %14.3f %14.3f %7.2fx" % (name, a, b, b / a if a else 0))


if __name__ == "__main__":
    main()
