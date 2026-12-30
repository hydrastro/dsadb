#!/usr/bin/env python3
"""Primary key order of 0.89.0 against sqlite3.

A resident table's INTEGER or BIGINT primary key can be read in order
through the ordered key view: key ranges longer than a few probes or open
on one side, and ORDER BY the key under a row limit, which stops reading
once the limit is met. The view is built on first use, extended by
inserts, and must stay correct under every change: inserts in and out of
key order, re-inserted keys, deletes, key updates, rolled back
transactions and savepoints, TRUNCATE and its rollback.

Random workloads run the same statements on DSADB and SQLite and compare
every query result exactly (ORDER BY the key is a total order). The
integrity check, which verifies the view, runs throughout.

Usage: key_order.py DSADB_MODULE.so
"""
import decimal
import importlib.util
import random
import sqlite3
import sys

ROUNDS = 24
STEPS = 600


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Pair:
    def __init__(self, dsadb, key_type, rng):
        self.rng = rng
        self.ours = dsadb.connect(memory_limit=64 << 20)
        self.lite = sqlite3.connect(":memory:", isolation_level=None)
        self.big = key_type == "BIGINT"
        for db in (self.ours, self.lite):
            db.execute("CREATE TABLE k (id %s PRIMARY KEY, v INTEGER NOT NULL, w INTEGER)" % key_type)
        self.queries = self.statements = 0
        self.depth = 0

    def run(self, sql, params=(), lite_sql=None):
        """Run on both; both must succeed or both must fail."""
        error = None
        try:
            ours = self.ours.execute(sql, params)
        except Exception as e:   # noqa: BLE001 - compared below
            ours, error = None, e
        try:
            lite = self.lite.execute(lite_sql or sql, lite_params(params)).fetchall()
        except sqlite3.Error as e:
            if error is None:
                raise AssertionError("SQLite failed, DSADB did not: %s %r: %s" % (sql, params, e))
            return None, None
        if error is not None:
            raise AssertionError("DSADB failed, SQLite did not: %s %r: %s" % (sql, params, error))
        self.statements += 1
        return ours, lite

    def query(self, sql, params=(), ordered=True, lite_sql=None):
        ours, lite = self.run(sql, params, lite_sql)
        if ours is None:
            return
        ours = [tuple(int(x) if isinstance(x, decimal.Decimal) else x for x in row) for row in ours]
        lite = [tuple(row) for row in lite]
        if not ordered:
            ours, lite = sorted(ours, key=repr), sorted(lite, key=repr)
        if ours != lite:
            raise AssertionError("%s %r\n  dsadb  %s\n  sqlite %s" % (sql, params, ours[:12], lite[:12]))
        self.queries += 1

    def keys(self):
        return [row[0] for row in self.lite.execute("SELECT id FROM k ORDER BY id")]

    def key(self, wide=False):
        if self.big and (wide or self.rng.random() < 0.3):
            return self.rng.choice([1, -1]) * self.rng.randrange(1 << 33, 1 << 45)
        return self.rng.randrange(-300, 3000)

    def bound(self):
        rng = self.rng
        keys = self.keys()
        r = rng.random()
        if keys and r < 0.55:
            return rng.choice(keys) + rng.choice([0, 0, 1, -1])
        if r < 0.65:
            return None
        if r < 0.75:
            return decimal.Decimal(rng.randrange(-3000, 30000)) / 10
        if r < 0.82:
            return rng.randrange(-3000, 30000) / 4.0
        if self.big and r < 0.9:
            return self.key(wide=True)
        return rng.randrange(-500, 3500)


def lite_params(params):
    """sqlite3 takes Decimal only through float; the bounds above are exact in binary or compare equally."""
    return tuple(float(p) if isinstance(p, decimal.Decimal) else p for p in params)


def change(p):
    rng = p.rng
    kind = rng.randrange(13)
    keys = p.keys()
    if kind <= 2:
        # Appended keys keep the view in order; others go to its pending list.
        top = (keys[-1] if keys else 0)
        k = top + rng.randrange(1, 4) if kind == 0 else p.key()
        p.run("INSERT INTO k VALUES (?, ?, ?)", (k, rng.randrange(100), rng.choice([None, 1, 2])))
    elif kind == 3:
        rows = [(p.key(), rng.randrange(100), None) for _ in range(rng.randrange(1, 12))]
        rows = list({r[0]: r for r in rows}.values())
        rows = [r for r in rows if r[0] not in set(keys)]
        for db in (p.ours, p.lite):
            db.executemany("INSERT INTO k VALUES (?, ?, ?)", rows)
    elif kind == 4 and keys:
        p.run("DELETE FROM k WHERE id = ?", (rng.choice(keys),))
    elif kind == 5:
        lo = p.bound()
        op = rng.choice([">", ">=", "<", "<="])
        if rng.random() < 0.7 and keys and lo is not None:
            # Keep most range deletes small.
            lo = keys[-1] - rng.randrange(0, 6) if op in (">", ">=") else keys[0] + rng.randrange(0, 6)
        p.run("DELETE FROM k WHERE id %s ?" % op, (lo,), )
    elif kind == 6:
        lo, hi = p.bound(), p.bound()
        p.run("UPDATE k SET v = v + 1, w = ? WHERE id BETWEEN ? AND ?",
              (rng.randrange(5), lo, hi))
    elif kind == 7:
        lo = p.bound()
        p.run("UPDATE k SET v = v * 2 %% 97 WHERE id %s ?" % rng.choice([">", "<", ">=", "<="]),
              (lo,))
    elif kind == 8 and keys:
        # Key updates that cannot collide: moved far above or below the others.
        k = rng.choice(keys)
        shift = 10_000_000 if rng.random() < 0.5 else -10_000_000
        if p.big:
            shift *= 1000
        p.run("UPDATE k SET id = id + ? WHERE id = ?", (shift, k))
    elif kind == 9 and keys:
        k = rng.choice(keys)
        top = keys[-1]
        p.run("UPDATE k SET id = ? WHERE id = ?", (top + rng.randrange(1, 9), k))
    elif kind == 10 and keys:
        gone = rng.choice(keys)
        p.run("DELETE FROM k WHERE id = ?", (gone,))
        p.run("INSERT INTO k VALUES (?, ?, ?)", (gone, 7, 7))
    elif kind == 11:
        transaction(p)
    else:
        if rng.random() < 0.3:
            p.ours.execute("BEGIN")
            p.lite.execute("BEGIN")
            p.ours.execute("TRUNCATE TABLE k")
            p.lite.execute("DELETE FROM k")
            for _ in range(rng.randrange(4)):
                p.run("INSERT INTO k VALUES (?, ?, ?)", (p.key(), 1, None))
            for _ in range(rng.randrange(3)):
                probe(p)
            end = rng.choice(["ROLLBACK", "ROLLBACK", "COMMIT"])
            p.ours.execute(end)
            p.lite.execute(end)


def transaction(p):
    rng = p.rng
    p.ours.execute("BEGIN")
    p.lite.execute("BEGIN")
    savepoint = False
    for i in range(rng.randrange(1, 7)):
        if i == 2 and rng.random() < 0.5:
            p.ours.execute("SAVEPOINT s")
            p.lite.execute("SAVEPOINT s")
            savepoint = True
        if rng.random() < 0.6:
            change_simple(p)
        else:
            probe(p)
    if savepoint and rng.random() < 0.5:
        p.ours.execute("ROLLBACK TO SAVEPOINT s")
        p.lite.execute("ROLLBACK TO SAVEPOINT s")
        probe(p)
    end = rng.choice(["ROLLBACK", "COMMIT"])
    p.ours.execute(end)
    p.lite.execute(end)


def change_simple(p):
    rng = p.rng
    keys = p.keys()
    r = rng.random()
    if r < 0.4 or not keys:
        k = p.key() if rng.random() < 0.5 else (keys[-1] + 1 if keys else 1)
        p.run("INSERT INTO k VALUES (?, ?, ?)", (k, rng.randrange(100), None))
    elif r < 0.6:
        p.run("DELETE FROM k WHERE id = ?", (rng.choice(keys),))
    elif r < 0.8:
        p.run("UPDATE k SET id = id + ? WHERE id = ?", (20_000_000 * (1000 if p.big else 1), rng.choice(keys)))
    else:
        p.run("UPDATE k SET v = v + 3 WHERE id > ?", (p.bound(),))


def probe(p):
    rng = p.rng
    shape = rng.randrange(13)
    lo, hi = p.bound(), p.bound()
    n = rng.randrange(0, 25)
    m = rng.randrange(0, 6)
    if shape == 0:
        p.query("SELECT id, v FROM k WHERE id > ? ORDER BY id LIMIT %d" % n, (lo,), lite_sql=None)
    elif shape == 1:
        p.query("SELECT id, v FROM k WHERE id >= ? AND id < ? ORDER BY id DESC LIMIT %d OFFSET %d" % (n, m),
                (lo, hi))
    elif shape == 2:
        p.query("SELECT id, w FROM k WHERE id BETWEEN ? AND ? ORDER BY id", (lo, hi))
    elif shape == 3:
        op = rng.choice([">", ">=", "<", "<="])
        p.query("SELECT COUNT(*), SUM(v) FROM k WHERE id %s ?" % op, (lo,))
    elif shape == 4:
        p.query("SELECT id FROM k WHERE id <= ? AND v %% 3 = 0 ORDER BY id DESC LIMIT %d" % n, (hi,))
    elif shape == 5:
        p.query("SELECT id, v FROM k ORDER BY id%s LIMIT ? OFFSET ?" % rng.choice(["", " DESC", " ASC"]), (n, m))
    elif shape == 6:
        p.query("SELECT id FROM k WHERE ? < id ORDER BY id LIMIT %d" % n, (lo,))
    elif shape == 7:
        a, b = lite_params((lo, hi))
        ours = p.ours.execute("SELECT id, v FROM k WHERE id BETWEEN SYMMETRIC ? AND ? ORDER BY id", (lo, hi))
        if a is None or b is None:
            lite = []
        else:
            lite = p.lite.execute("SELECT id, v FROM k WHERE id BETWEEN min(?, ?) AND max(?, ?) ORDER BY id",
                                  (a, b, a, b)).fetchall()
        ours = [tuple(int(x) if isinstance(x, decimal.Decimal) else x for x in row) for row in ours]
        if ours != [tuple(r) for r in lite]:
            raise AssertionError("SYMMETRIC %r %r: %s vs %s" % (lo, hi, ours[:8], lite[:8]))
        p.queries += 1
    elif shape == 8:
        p.query("SELECT id FROM k WHERE id > ? ORDER BY id FETCH FIRST %d ROWS ONLY" % max(1, n), (lo,),
                lite_sql="SELECT id FROM k WHERE id > ? ORDER BY id LIMIT %d" % max(1, n))
    elif shape == 9:
        p.query("SELECT id, v FROM k WHERE id < ? AND id > ? ORDER BY id DESC, v LIMIT %d" % n, (hi, lo))
    elif shape == 10:
        p.query("SELECT v, id FROM k WHERE id >= ? ORDER BY id LIMIT %d OFFSET %d" % (n, m), (lo,))
    elif shape == 11:
        p.query("SELECT id, v, w FROM k WHERE id > ?", (lo,), ordered=False)
    else:
        # ROW_ID order is DSADB's own: a key range must not disturb it.
        # id + 0 hides the range from the planner.
        tail = rng.choice(["", " DESC"]) + rng.choice(["", " LIMIT %d" % n])
        op = rng.choice([">", "<", ">=", "<="])
        fast = p.ours.execute("SELECT id FROM k WHERE id %s ? ORDER BY ROW_ID()%s" % (op, tail), (lo,))
        slow = p.ours.execute("SELECT id FROM k WHERE id + 0 %s ? ORDER BY ROW_ID()%s" % (op, tail), (lo,))
        if fast != slow:
            raise AssertionError("ROW_ID order %s %r: %s vs %s" % (op + tail, lo, fast[:8], slow[:8]))
        p.queries += 1


def scenario(dsadb, seed, key_type, layout):
    rng = random.Random(seed)
    p = Pair(dsadb, key_type, rng)
    count = rng.randrange(40, 900)
    if layout == "ascending":
        ids = list(range(1, count + 1))
    elif layout == "descending":
        ids = list(range(count, 0, -1))
    else:
        ids = rng.sample(range(-200, 4 * count), count)
    rows = [(i * (1 << 32) if p.big and rng.random() < 0.1 else i, rng.randrange(100), None) for i in ids]
    rows = list({r[0]: r for r in rows}.values())
    for db in (p.ours, p.lite):
        db.executemany("INSERT INTO k VALUES (?, ?, ?)", rows)
    for step in range(STEPS):
        if rng.random() < 0.45:
            change(p)
        else:
            probe(p)
        if step % 60 == 0:
            p.ours.integrity_check()
    p.ours.integrity_check()
    return p.queries, p.statements


def explain(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE e (id INTEGER PRIMARY KEY, v INTEGER)")
    db.executemany("INSERT INTO e VALUES (?, ?)", [(i, i) for i in range(500)])
    plans = {
        "SELECT id FROM e WHERE id > ? ORDER BY id LIMIT 5": "ADAPTIVE PRIMARY KEY RANGE | TOP-N IN PRIMARY KEY ORDER",
        "SELECT id FROM e ORDER BY id DESC LIMIT 5": "SCAN TABLE | TOP-N IN PRIMARY KEY ORDER",
        "SELECT id FROM e ORDER BY id LIMIT ?": "SCAN TABLE | SORT (ADAPTIVE TOP-N IN PRIMARY KEY ORDER)",
        "SELECT COUNT(*) FROM e WHERE id < ?": "ADAPTIVE PRIMARY KEY RANGE | AGGREGATE",
        "SELECT COUNT(*) FROM e WHERE id BETWEEN 20 AND ?+30": "ADAPTIVE PRIMARY KEY RANGE | AGGREGATE",
        "SELECT COUNT(*) FROM e WHERE ?-1 < id AND id < 10+2": "ADAPTIVE PRIMARY KEY RANGE | AGGREGATE",
        "SELECT COUNT(*) FROM e WHERE id BETWEEN 20 AND v+30": "SCAN TABLE | AGGREGATE",
        "SELECT id FROM e ORDER BY v LIMIT 5": "SCAN TABLE | TOP-N",
    }
    for sql, plan in plans.items():
        params = (3,) if "?" in sql else ()
        got = db.execute("EXPLAIN " + sql, params)[0][0]
        if got != plan:
            raise AssertionError("EXPLAIN %s: %s, expected %s" % (sql, got, plan))
    return len(plans)


def bounds(dsadb):
    with dsadb.connect() as db:
        db.execute("CREATE TABLE k (id INT PRIMARY KEY, v INT)")
        # A speculative evaluation cannot raise an error on an empty input.
        sql = "SELECT COUNT(*) FROM k WHERE id BETWEEN ? AND ?+1"
        assert db.execute(sql, (None, 2147483647)) == [(0,)]
        db.execute("INSERT INTO k SELECT value, value%17 FROM generate_series(1,2000)")
        assert "USED KEY RANGE" in db.execute("EXPLAIN ANALYZE " + sql, (10, 20))[0][0]
        assert "USED KEY RANGE" not in db.execute("EXPLAIN ANALYZE " + sql, (1, 1999))[0][0]
        for lo, hi in [(30, 50), (1000, 1100), (50, 30), (13, None), (None, 30), (1, 1999),
                       (1990, 2147483646), (50, 52.75), (50, decimal.Decimal("58.50"))]:
            expected = sum(lo is not None and hi is not None and lo <= k <= hi+1 for k in range(1, 2001))
            assert db.execute(sql, (lo, hi)) == [(expected,)], (lo, hi)
        assert db.execute("SELECT id FROM k WHERE 10-1 < id AND id < 10+4 ORDER BY id DESC LIMIT 2") == [(13,), (12,)]
        assert db.execute("SELECT count(*) FROM k WHERE id BETWEEN SYMMETRIC 11+1 AND 10-1") == [(4,)]
        assert db.execute("SELECT count(*) FROM k WHERE id BETWEEN 1+1 AND 12-1 AND v%2=0") == [(5,)]
        for lo in (1, None):
            try:
                db.execute(sql, (lo, 2147483647))
            except dsadb.Error as e:
                assert "integer out of range" in str(e), e
            else:
                raise AssertionError("a failed bound must leave the overflow to the row predicate")


def main():
    dsadb = load_module(sys.argv[1])
    bounds(dsadb)
    queries = statements = 0
    for i in range(ROUNDS):
        key_type = "BIGINT" if i % 3 == 2 else "INTEGER"
        layout = ("ascending", "random", "descending")[i % 3 if i % 2 else 0]
        q, s = scenario(dsadb, 8900 + i, key_type, layout)
        queries += q
        statements += s
    plans = explain(dsadb)
    print("primary key order: %d queries, %d statements compared, %d plans" % (queries, statements, plans))


if __name__ == "__main__":
    main()
