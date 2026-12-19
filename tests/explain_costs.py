#!/usr/bin/env python3
"""EXPLAIN (COSTS): each base table's engine, rows, kept rows and cost.

For many statement shapes (scans, key and index searches, ranges, joins
of each kind, aggregates, grouping, subqueries, CTEs, views, VALUES, set
queries, system views), EXPLAIN (COSTS) must give plain EXPLAIN's plan
followed by " | COSTS " and one entry per base table it can estimate,
each naming an engine dsadb_engines lists. After ANALYZE, the rows kept
by one table's equality and range conditions must be near the true
counts; costs must follow cost_row and cost_probe; (COSTS OFF) and plain
EXPLAIN must not change.

Usage: explain_costs.py DSADB_MODULE.so
"""
import importlib.util
import re
import sys

CHECKS = [0]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


ENTRY = re.compile(r"^(\w+): ([a-z -]+), (\d+) rows, keeps (\d+), cost ([0-9.e+]+)( .*)?$")

SHAPES = [
    "SELECT * FROM t",
    "SELECT count(*) FROM t WHERE v > 'v5'",
    "SELECT * FROM t WHERE g = 7",
    "SELECT * FROM t WHERE id = 7",
    "SELECT * FROM t WHERE id IN (1, 2, 3)",
    "SELECT * FROM t WHERE id BETWEEN 10 AND 20",
    "SELECT * FROM t WHERE g BETWEEN 3 AND 9 ORDER BY g",
    "SELECT g, count(*) FROM t GROUP BY g",
    "SELECT * FROM u JOIN t ON t.id = u.t_id WHERE u.w = 3 AND t.g < 10",
    "SELECT * FROM u JOIN t ON t.g = u.w",
    "SELECT * FROM u LEFT JOIN t ON t.id = u.t_id",
    "SELECT * FROM t, u WHERE t.g = u.w AND t.id < 5",
    "SELECT * FROM t WHERE id IN (SELECT t_id FROM u WHERE w = 1)",
    "WITH x AS (SELECT * FROM t WHERE g = 1) SELECT * FROM x JOIN u ON u.t_id = x.id",
    "SELECT * FROM tv WHERE g = 2",
    "SELECT * FROM (SELECT g FROM t) d",
    "SELECT * FROM (VALUES (1), (2)) v(x)",
    "SELECT g FROM t UNION SELECT w FROM u",
    "SELECT * FROM information_schema.tables",
    "SELECT 1",
]


def entries(plan):
    if " | COSTS " not in plan:
        return None
    tail = plan.split(" | COSTS ", 1)[1]
    return [ENTRY.match(e) for e in tail.split("; ")]


def main():
    dsadb = load(sys.argv[1])
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, g INTEGER, v TEXT)")
    db.execute("CREATE TABLE u (id INTEGER PRIMARY KEY, t_id INTEGER, w INTEGER)")
    db.execute("CREATE INDEX tg ON t (g)")
    db.execute("CREATE VIEW tv AS SELECT * FROM t WHERE id > 100")
    db.execute("INSERT INTO t SELECT i, i % 50, 'v' || i FROM generate_series(1, 10000) AS s(i)")
    db.execute("INSERT INTO u SELECT i, i % 10000 + 1, i % 7 FROM generate_series(1, 30000) AS s(i)")
    engines = {r[0] for r in db.execute("SELECT engine FROM dsadb_engines")} | {"hash join"}
    for analyzed in (False, True):
        if analyzed:
            db.execute("ANALYZE")
        for q in SHAPES:
            plain = db.execute("EXPLAIN " + q)[0][0]
            off = db.execute("EXPLAIN (COSTS OFF) " + q)[0][0]
            costs = db.execute("EXPLAIN (COSTS) " + q)[0][0]
            check(off == plain, ("COSTS OFF changes the plan", q))
            got = entries(costs)
            if got is None:
                check(costs == plain, ("no estimate, the plan as it is", q, costs))
                continue
            check(costs.startswith(plain + " | COSTS "), ("the plan first", q, costs))
            for m in got:
                check(m is not None, ("an entry's form", q, costs))
                check(m.group(2) in engines, ("an engine dsadb_engines lists", q, m.group(2)))
                check(int(m.group(4)) <= int(m.group(3)) + 1, ("keeps no more than it has", q, costs))
    # Estimates near the truth, by the statistics.
    for cond in ("g = 7", "g < 10", "g BETWEEN 3 AND 9", "id = 7", "id < 100", "v = 'v42'"):
        actual = db.execute("SELECT count(*) FROM t WHERE " + cond)[0][0]
        m = entries(db.execute("EXPLAIN (COSTS) SELECT * FROM t WHERE " + cond)[0][0])[0]
        kept = int(m.group(4))
        check(abs(kept - actual) <= max(5, actual * 0.25), ("an estimate near the truth", cond, kept, actual))
    # Costs in the engines' units.
    scan = entries(db.execute("EXPLAIN (COSTS) SELECT * FROM t WHERE v > 'v'")[0][0])[0]
    check(scan.group(2) == "row scan" and float(scan.group(5)) == 10000 * 100, ("a scan's cost", scan.group(0)))
    db.execute("SET cost_row = 200")
    scan = entries(db.execute("EXPLAIN (COSTS) SELECT * FROM t WHERE v > 'v'")[0][0])[0]
    check(float(scan.group(5)) == 10000 * 200, ("cost_row moves it", scan.group(0)))
    db.execute("SET cost_probe = 1000")
    key = entries(db.execute("EXPLAIN (COSTS) SELECT * FROM t WHERE id = 7")[0][0])[0]
    check(key.group(2) == "primary key" and float(key.group(5)) == 1000 + 1 * 200, ("a probe's cost", key.group(0)))
    db.close()
    print("explain costs: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
