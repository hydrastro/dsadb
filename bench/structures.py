#!/usr/bin/env python3
"""What each structure costs and buys: the maps and ordered views a
setting or CREATE INDEX ... WITH (map = ..., order = ...) chooses, timed on
the same random data in one process.

  churn      one random insert, then one range read (ORDER BY ... LIMIT
             10 from a random point): the sorted array merges every write
             into the whole view, the trees take each in O(log n)
  ranges     range reads with no writes between: the array's best case
  equality   lookups of one key through the index's map
  group      GROUP BY a text key with many groups, per group_map
  join       a hash join on a text key, per join_map
  distinct   COUNT(DISTINCT ...) of text keys, per distinct_map

(A single INTEGER key's joins and GROUP BY use tables of their own, which
no setting changes: the maps serve the other keys.)
  unique     inserts into a table with a UNIQUE key, per unique_map

Each case runs for --seconds (at least --min-ops operations); the median
of --repeats runs is reported as operations per second, then each
structure's speed against the default (swiss maps, the sorted array).

Usage: structures.py DSADB_MODULE.so [--rows N] [--seconds S] [--repeats R]
                     [--sections a,b,...] [--json FILE]
"""
import argparse
import importlib.util
import json
import random
import statistics
import time

ORDERS = ["auto", "array", "ab", "ab(a=16,b=64)", "weight_balanced", "randomized", "treap", "avl", "chromatic",
          "chromatic(deferred=on)"]
ROOM_MAPS = ["swiss", "robin_hood", "open(probe=linear,discipline=robin_hood)", "open(probe=double)"]
MAPS = ROOM_MAPS + ["cuckoo", "cuckoo(ways=3,slots=8)", "coalesced", "linear", "extendible(bucket=32)"]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def timed(step, seconds, min_ops):
    """Operations per second of step() (which returns how many it did)."""
    done = 0
    start = time.perf_counter()
    while True:
        done += step()
        elapsed = time.perf_counter() - start
        if elapsed >= seconds and done >= min_ops:
            return done / elapsed


def best_of(run, repeats):
    return statistics.median(run() for _ in range(repeats))


def table(db, rows, rng):
    groups = max(1, rows // 10)
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, k INTEGER, g INTEGER, s TEXT, c TEXT)")
    db.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?)",
                   [(i, rng.randrange(rows * 4), rng.randrange(groups), "s%07d" % rng.randrange(rows * 4),
                     "c%06d" % rng.randrange(groups)) for i in range(1, rows + 1)])
    db.execute("CREATE TABLE d (c TEXT, w INTEGER)")
    db.executemany("INSERT INTO d VALUES (?, ?)", [("c%06d" % i, i) for i in range(groups)])


def section_churn(dsadb, args, rng, out):
    for kind in ORDERS:
        db = dsadb.connect(memory_limit=1 << 30)
        table(db, args.rows, rng)
        db.execute("CREATE INDEX tk ON t (k) WITH (order = '%s')" % kind)
        db.execute("SELECT count(*) FROM t WHERE k > 0")
        next_id = [args.rows + 1]

        def step():
            db.execute("INSERT INTO t VALUES (?, ?, 0, 'x', 'c0')", (next_id[0], rng.randrange(args.rows * 4)))
            next_id[0] += 1
            db.execute("SELECT id FROM t WHERE k >= ? ORDER BY k LIMIT 10", (rng.randrange(args.rows * 4),))
            return 1
        out.append(("churn", kind, best_of(lambda: timed(step, args.seconds, args.min_ops), args.repeats)))
        db.close()


def section_ranges(dsadb, args, rng, out):
    for kind in ORDERS:
        db = dsadb.connect(memory_limit=1 << 30)
        table(db, args.rows, rng)
        db.execute("CREATE INDEX tk ON t (k) WITH (order = '%s')" % kind)
        db.execute("SELECT count(*) FROM t WHERE k > 0")

        def step():
            lo = rng.randrange(args.rows * 4)
            db.execute("SELECT count(*) FROM t WHERE k BETWEEN ? AND ?", (lo, lo + 40))
            return 1
        out.append(("ranges", kind, best_of(lambda: timed(step, args.seconds, args.min_ops), args.repeats)))
        db.close()


def section_equality(dsadb, args, rng, out):
    for kind in ROOM_MAPS:
        db = dsadb.connect(memory_limit=1 << 30)
        table(db, args.rows, rng)
        db.execute("CREATE INDEX ts ON t (s) WITH (map = '%s', order = 'none')" % kind)

        def step():
            db.execute("SELECT id FROM t WHERE s = ?", ("s%07d" % rng.randrange(args.rows * 4),))
            return 1
        out.append(("equality", kind, best_of(lambda: timed(step, args.seconds, args.min_ops), args.repeats)))
        db.close()


def section_setting(dsadb, args, rng, out, name, setting, sql):
    for kind in MAPS:
        db = dsadb.connect(memory_limit=1 << 30)
        table(db, args.rows, rng)
        db.execute("SET columnar_scans = off")
        db.execute("SET %s = '%s'" % (setting, kind))

        def step():
            db.execute(sql)
            return 1
        out.append((name, kind, best_of(lambda: timed(step, args.seconds, max(3, args.min_ops // 10)),
                                        args.repeats)))
        db.close()


def section_unique(dsadb, args, rng, out):
    for kind in ROOM_MAPS:
        db = dsadb.connect(memory_limit=1 << 30)
        db.execute("SET unique_map = '%s'" % kind)
        db.execute("CREATE TABLE u (id INTEGER PRIMARY KEY, s TEXT UNIQUE)")
        counter = [0]

        def step():
            base = counter[0]
            counter[0] += 1000
            db.execute("INSERT INTO u SELECT x, 'k' || CAST(x AS TEXT) FROM generate_series(?, ?) AS g(x)",
                       (base, base + 999))
            return 1000
        out.append(("unique", kind, best_of(lambda: timed(step, args.seconds, args.min_ops), args.repeats)))
        db.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("module")
    parser.add_argument("--rows", type=int, default=20000)
    parser.add_argument("--seconds", type=float, default=0.5)
    parser.add_argument("--min-ops", type=int, default=50)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--seed", type=int, default=8)
    parser.add_argument("--sections", default="churn,ranges,equality,group,join,distinct,unique")
    parser.add_argument("--json")
    args = parser.parse_args()
    dsadb = load(args.module)
    rng = random.Random(args.seed)
    out = []
    sections = args.sections.split(",")
    if "churn" in sections:
        section_churn(dsadb, args, rng, out)
    if "ranges" in sections:
        section_ranges(dsadb, args, rng, out)
    if "equality" in sections:
        section_equality(dsadb, args, rng, out)
    if "group" in sections:
        section_setting(dsadb, args, rng, out, "group", "group_map",
                        "SELECT c, count(*), sum(k) FROM t GROUP BY c")
    if "join" in sections:
        section_setting(dsadb, args, rng, out, "join", "join_map",
                        "SELECT count(*), sum(d.w) FROM t JOIN d ON d.c = t.c")
    if "distinct" in sections:
        section_setting(dsadb, args, rng, out, "distinct", "distinct_map",
                        "SELECT count(DISTINCT s), count(DISTINCT c) FROM t")
    if "unique" in sections:
        section_unique(dsadb, args, rng, out)
    baseline = {}
    for name, kind, rate in out:
        if kind in ("auto", "swiss"):
            baseline[name] = rate
    print("%-9s %-42s %14s %8s" % ("case", "structure", "ops/s", "vs dflt"))
    for name, kind, rate in out:
        print("%-9s %-42s %14.1f %7.2fx" % (name, kind, rate, rate / baseline[name] if baseline.get(name) else 0))
    if args.json:
        with open(args.json, "w") as f:
            json.dump([{"case": n, "structure": k, "ops_per_second": r} for n, k, r in out], f, indent=1)


if __name__ == "__main__":
    main()
