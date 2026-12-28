#!/usr/bin/env python3
"""COUNT over a primary key interval on paged readers (PAGE RANGE COUNT),
against the resident database.

Blocks of an indexed snapshot that the interval covers count from their
summaries; a block it covers in part, with consecutive INTEGER keys and
no changed rows, counts the keys in the interval from its ends without
reading them; others read their rows. Random intervals (BETWEEN, its
SYMMETRIC form, comparisons either way round, equalities, IS NOT
DISTINCT FROM, two or three of them under AND, NULL and double bounds,
literals and parameters) are counted on dense keys, sparse ones,
negative ones and keys with deleted rows, read from an indexed snapshot
and from a live directory before and after changes; EXPLAIN must show
the block count, and the counts must be the resident ones.

Usage: paged_counts.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import os
import random
import shutil
import sys
import tempfile


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CHECKS = [0]


def bound(rng, low, high):
    roll = rng.random()
    if roll < 0.04:
        return None
    if roll < 0.08:
        return rng.randint(low, high) + 0.5
    return rng.randint(low - 300, high + 300)


def term(rng, low, high):
    """A term of the interval with its parameters: (text, params)."""
    a, b = bound(rng, low, high), bound(rng, low, high)
    shape = rng.randrange(9)
    if shape == 0:
        return "id BETWEEN ? AND ?", [a, b]
    if shape == 1:
        return "id BETWEEN SYMMETRIC ? AND ?", [a, b]
    if shape == 2:
        return "id %s ?" % rng.choice([">", ">=", "<", "<="]), [a]
    if shape == 3:
        return "? %s id" % rng.choice([">", ">=", "<", "<="]), [a]
    if shape == 4:
        return "id = ?", [a]
    if shape == 5:
        return "id IS NOT DISTINCT FROM ?", [a]
    if shape == 6:
        # Literals rather than parameters.
        x, y = sorted([rng.randint(low - 50, high + 50), rng.randint(low - 50, high + 50)])
        return "id BETWEEN %d AND %d" % (x, y), []
    if shape == 7:
        x = rng.randint(low - 50, high + 50)
        return "id %s %d" % (rng.choice([">", ">=", "<", "<="]), x), []
    x = rng.randint(low, high)
    return "id >= ? AND id < ?", [x, x + rng.choice([1, 2, 63, 64, 255, 256, 257, 600])]


def query(rng, low, high):
    terms = [term(rng, low, high) for _ in range(rng.choice([1, 1, 1, 2, 3]))]
    what = rng.choice(["COUNT(*)", "COUNT(id)", "COUNT(*), COUNT(id)"])
    sql = "SELECT %s FROM t WHERE %s" % (what, " AND ".join(t for t, _ in terms))
    params = [p for _, ps in terms for p in ps]
    return sql, params


def keys_for(rng, layout, n):
    if layout == "dense":
        start = rng.randint(-1000, 1000)
        return list(range(start, start + n))
    if layout == "negative":
        return list(range(-n, 0))
    if layout == "sparse":
        return sorted(rng.sample(range(0, 4 * n), n))
    # Dense with runs taken out.
    keys = list(range(1, n + 1))
    for _ in range(8):
        at = rng.randrange(n)
        del keys[at:at + rng.randint(1, 40)]
    return keys


def compare(reader, resident, rng, low, high, count, context, explain=True):
    for _ in range(count):
        sql, params = query(rng, low, high)
        want = resident.execute(sql, params)
        got = reader.execute(sql, params)
        assert got == want, (context, sql, params, got, want)
        CHECKS[0] += 1
        if explain and not any(isinstance(p, float) for p in params):
            plan = reader.execute("EXPLAIN " + sql, params)[0][0]
            assert "PAGE RANGE COUNT" in plan, (context, sql, plan)


def main():
    dsadb = load(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 8
    work = tempfile.mkdtemp(prefix="dsadb-paged-counts-")
    try:
        for r in range(rounds):
            rng = random.Random(9100 + r)
            layout = ["dense", "negative", "sparse", "holes"][r % 4]
            n = rng.choice([700, 3000, 9000])
            keys = keys_for(rng, layout, n)
            resident = dsadb.connect(memory_limit=1 << 28)
            resident.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER, s TEXT)")
            for i in range(0, len(keys), 100):
                part = keys[i:i + 100]
                resident.execute("INSERT INTO t VALUES %s" % ", ".join("(%d, %d, 'r%d')" % (k, k % 7, k)
                                                                      for k in part))
            if layout == "holes":
                resident.execute("DELETE FROM t WHERE id % 97 = 5")
            low, high = min(keys), max(keys)
            snap = os.path.join(work, "t%d.dsix" % r)
            resident.save_indexed(snap)
            reader = dsadb.connect(snapshot=snap)
            compare(reader, resident, rng, low, high, 300, (layout, n, "snapshot"))
            reader.close()
            # A live directory: its base, then changes over it (the rows
            # of changed blocks are read).
            live = os.path.join(work, "live%d" % r)
            db = dsadb.connect(live=live, memory_limit=1 << 28)
            db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER, s TEXT)")
            for i in range(0, len(keys), 100):
                part = keys[i:i + 100]
                db.execute("INSERT INTO t VALUES %s" % ", ".join("(%d, %d, 'r%d')" % (k, k % 7, k) for k in part))
            if layout == "holes":
                db.execute("DELETE FROM t WHERE id % 97 = 5")
            db.execute("CHECKPOINT")
            db.close()
            reader = dsadb.connect(live=live, reader=True)
            compare(reader, resident, rng, low, high, 100, (layout, n, "live base"), explain=False)
            reader.close()
            db = dsadb.connect(live=live, memory_limit=1 << 28)
            for sql in ["DELETE FROM t WHERE id % 13 = 3", "INSERT INTO t VALUES (%d, 1, 'x')" % (high + 5),
                        "UPDATE t SET v = v + 1 WHERE id % 5 = 0"]:
                db.execute(sql)
                resident.execute(sql)
            db.close()
            reader = dsadb.connect(live=live, reader=True)
            compare(reader, resident, rng, low, high + 10, 100, (layout, n, "live changed"), explain=False)
            reader.close()
            resident.close()
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("paged range counts: %d compared over %d rounds" % (CHECKS[0], rounds))


if __name__ == "__main__":
    main()
