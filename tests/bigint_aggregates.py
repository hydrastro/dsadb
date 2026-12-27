#!/usr/bin/env python3
"""COUNT, and SUM of INTEGERs, are BIGINT, as in PostgreSQL.

Random tables of INTEGER columns, their values at the ends of the range
and NULLs included, of fewer and more than 64 rows (the column mirror's
threshold, so its paths run too), answer counts and sums however they
are computed: over the whole table, with WHERE, FILTER and DISTINCT,
grouped (with HAVING and ORDER BY on them), in windows of each frame
kind, under arithmetic, and in a derived table, against Python's
integers. A sum that leaves INTEGER's range goes on as the BIGINT it is
declared, and so does a count. pg_typeof and a table made from the query
name the type bigint.

    python3 tests/bigint_aggregates.py MODULE [SEEDS] [FIRST]
"""
import importlib.util
import random
import sys

EDGES = [None, 0, 1, -1, 7, 2 ** 31 - 1, 2 ** 31 - 2, -2 ** 31, -2 ** 31 + 1, 2 ** 30, -2 ** 30, 1000000000]


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Checks:
    def __init__(self):
        self.count = 0

    def eq(self, got, want, what):
        self.count += 1
        if got != want:
            raise AssertionError("%s: got %r, want %r" % (what, got, want))


def total(values):
    present = [v for v in values if v is not None]
    return sum(present) if present else None


def window_sum(rows, i, lo, hi):
    return total(r["x"] for r in rows[max(lo, 0):min(hi, len(rows) - 1) + 1])


class Run:
    def __init__(self, dsadb, rng, checks):
        self.db = dsadb.connect()
        self.rng, self.checks = rng, checks
        self.db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, k INTEGER, x INTEGER, y INTEGER)")
        n = rng.choice([rng.randint(1, 30), rng.randint(64, 200)])
        self.rows = []
        big = rng.random() < 0.7
        for i in range(1, n + 1):
            pick = (lambda: rng.choice(EDGES)) if big else (lambda: rng.choice([None, 0, 1, -3, 50]))
            row = {"id": i, "k": rng.randint(1, 4), "x": pick(), "y": pick()}
            self.rows.append(row)
        for r in self.rows:
            self.db.execute("INSERT INTO t VALUES (?, ?, ?, ?)", (r["id"], r["k"], r["x"], r["y"]))

    def check(self, sql, want, params=()):
        for _ in range(2):
            got = self.db.execute(sql, params) if params else self.db.execute(sql)
            self.checks.eq(got, want, sql + " " + repr(params))

    def where(self, row, low):
        return row["y"] is not None and row["y"] > low

    def step(self):
        rng, rows = self.rng, self.rows
        kind = rng.randrange(9)
        if kind == 0:
            self.check("SELECT count(*), count(x), sum(x), sum(y) FROM t",
                       [(len(rows), sum(r["x"] is not None for r in rows), total(r["x"] for r in rows),
                         total(r["y"] for r in rows))])
        elif kind == 1:
            low = rng.choice([-2 ** 31, -1, 0, 5, 2 ** 30])
            kept = [r for r in rows if self.where(r, low)]
            self.check("SELECT count(*), sum(x), count(x) FROM t WHERE y > ?",
                       [(len(kept), total(r["x"] for r in kept), sum(r["x"] is not None for r in kept))], (low,))
        elif kind == 2:
            groups = {}
            for r in rows:
                groups.setdefault(r["k"], []).append(r)
            bound = rng.choice([-2 ** 32, -1, 0, 2 ** 31, 3 * 2 ** 31])
            want = [(k, len(g), total(r["x"] for r in g)) for k, g in sorted(groups.items())]
            self.check("SELECT k, count(*), sum(x) FROM t GROUP BY k ORDER BY k", want)
            have = [w for w in want if w[2] is not None and w[2] > bound]
            self.check("SELECT k, count(*), sum(x) FROM t GROUP BY k HAVING sum(x) > ? ORDER BY k", have, (bound,))
            order = sorted([w for w in want], key=lambda w: (w[2] is None, w[2] if w[2] is not None else 0, w[0]))
            self.check("SELECT k, count(*), sum(x) FROM t GROUP BY k ORDER BY sum(x) NULLS LAST, k", order)
        elif kind == 3:
            sx, sy, n = total(r["x"] for r in rows), total(r["y"] for r in rows), len(rows)
            self.check("SELECT sum(x) + 1, count(*) * 2147483647, sum(x) - sum(y), count(*) + 2147483647 FROM t",
                       [(None if sx is None else sx + 1, n * 2147483647,
                         None if sx is None or sy is None else sx - sy, n + 2147483647)])
        elif kind == 4:
            distinct = {r["x"] for r in rows if r["x"] is not None}
            self.check("SELECT sum(DISTINCT x), count(DISTINCT x) FROM t",
                       [(sum(distinct) if distinct else None, len(distinct))])
        elif kind == 5:
            a = [r for r in rows if r["x"] is not None and r["x"] > 0]
            b = [r for r in rows if r["y"] is not None and r["y"] < 0]
            self.check("SELECT count(*) FILTER (WHERE x > 0), sum(x) FILTER (WHERE y < 0), "
                       "count_if(x > 0) FROM t", [(len(a), total(r["x"] for r in b), len(a))])
        elif kind == 6:
            want = []
            parts = {}
            for r in rows:
                parts.setdefault(r["k"], []).append(r)
            for i, r in enumerate(rows):
                part = parts[r["k"]]
                j = part.index(r)
                want.append((r["id"], total(x["x"] for x in rows[:i + 1]), sum(x["x"] is not None for x in part),
                             total(x["x"] for x in part[max(j - 2, 0):j + 1]), len(rows)))
            self.check("SELECT id, sum(x) OVER (ORDER BY id), count(x) OVER (PARTITION BY k), "
                       "sum(x) OVER (PARTITION BY k ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW), "
                       "count(*) OVER () FROM t ORDER BY id", want)
        elif kind == 7:
            groups = {}
            for r in rows:
                groups.setdefault(r["k"], []).append(total(x["x"] for x in [r]))
            sums = [total(v for v in vs) for vs in groups.values()]
            present = [s for s in sums if s is not None]
            self.check("SELECT max(s), min(s), count(*) FROM (SELECT k, sum(x) AS s FROM t GROUP BY k) AS g",
                       [(max(present) if present else None, min(present) if present else None, len(groups))])
        else:
            self.check("SELECT pg_typeof(count(*)), pg_typeof(sum(x)), pg_typeof(count_if(x > 0)) FROM t",
                       [("bigint", "bigint", "bigint")])
            self.check("SELECT pg_typeof(sum(x) OVER ()), pg_typeof(count(*) OVER ()) FROM t LIMIT 1",
                       [("bigint", "bigint")])


def fixed(dsadb, checks):
    db = dsadb.connect()
    db.execute("CREATE TABLE f (k INTEGER, x INTEGER)")
    db.execute("INSERT INTO f VALUES (1, 2147483647), (1, 2147483647), (2, -2147483648), (2, -2147483648)")
    checks.eq(db.execute("SELECT k, sum(x) FROM f GROUP BY k ORDER BY k"), [(1, 4294967294), (2, -4294967296)],
              "sums past both ends")
    checks.eq(db.execute("SELECT sum(x) FROM f"), [(-2,)], "past the range and back")
    db.execute("CREATE TABLE g AS SELECT k, count(*) AS n, sum(x) AS s FROM f GROUP BY k")
    checks.eq(db.execute("SELECT column_name, data_type FROM information_schema.columns WHERE table_name = 'g' "
                         "ORDER BY ordinal_position"), [("k", "integer"), ("n", "bigint"), ("s", "bigint")],
              "a table made from counts and sums")
    checks.eq(db.execute("SELECT * FROM g ORDER BY k"), [(1, 2, 4294967294), (2, 2, -4294967296)], "its rows")
    checks.eq(db.execute("SELECT sum(x) FROM f WHERE k > 5"), [(None,)], "a sum of no rows")
    checks.eq(db.execute("SELECT count(*) FROM f WHERE k > 5"), [(0,)], "a count of no rows")
    db.close()


def main():
    dsadb = load_module(sys.argv[1])
    seeds = int(sys.argv[2]) if len(sys.argv) > 2 else 25
    first = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    checks = Checks()
    for seed in range(first, first + seeds):
        rng = random.Random(seed)
        run = Run(dsadb, rng, checks)
        try:
            for _ in range(40):
                run.step()
        except Exception:
            print("seed %d failed" % seed)
            raise
        finally:
            run.db.close()
    fixed(dsadb, checks)
    print("bigint aggregates: %d checks passed" % checks.count)


if __name__ == "__main__":
    main()
