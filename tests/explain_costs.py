#!/usr/bin/env python3
"""EXPLAIN (COSTS): each base table's engine, rows, kept rows and cost.

For many statement shapes (scans, key and index searches, ranges, joins
of each kind, aggregates, grouping, subqueries, CTEs, views, VALUES, set
queries, system views), EXPLAIN (COSTS) must give plain EXPLAIN's plan
followed by " | COSTS " and one entry per base table it can estimate,
each naming an engine dsadb_engines lists. After ANALYZE, the rows kept
by one table's equality and range conditions must be near the true
counts; costs must follow cost_row and cost_probe; (COSTS OFF) and plain
EXPLAIN must not change. Each entry lists the paths rejected, priced the
same way: each an engine dsadb_engines lists (or a hash join), never the
chosen one, a cost and "costs more" only when it costs at least as much,
and the reasons an index cannot serve (a range on a hash index or a
unique key, no condition on its first column).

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
REJECTED = re.compile(r"^(row scan|primary key|btree index|hash index|hash join)(?: (\w+))?"
                      r"(?: cost ([0-9.e+]+)([a-z ,]*))? \(([^()]+)\)$")


def rejected(m):
    """An entry's rejected paths: (engine, name, cost, unit, reason)."""
    tail = m.group(6) or ""
    if " [rejected: " not in tail:
        return []
    body = tail.split(" [rejected: ", 1)[1]
    assert body.endswith("]"), tail
    out = []
    for part in re.split(r"(?<=\)), ", body[:-1]):
        r = REJECTED.match(part)
        assert r, (part, tail)
        out.append((r.group(1), r.group(2), float(r.group(3)) if r.group(3) else None, r.group(4) or "",
                    r.group(5)))
    return out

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
                for engine, name, cost, unit, reason in rejected(m):
                    check(engine in engines, ("a rejected engine dsadb_engines lists", q, engine))
                    check(engine != m.group(2) or name, ("never the chosen path", q, costs))
                    check((cost is None) == (reason not in ("costs more", "cheaper by this estimate, not chosen by "
                                                            "the planner's rules")), ("a cost with a price", q, costs))
                    if reason == "costs more" and not unit and not (m.group(6) or "").startswith(" a row"):
                        check(cost >= float(m.group(5)), ("costs more costs more", q, costs))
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
    check(key.group(2) == "primary key" and float(key.group(5)) == 1000 + 1 * 360, ("a probe's cost", key.group(0)))
    db.execute("SET cost_index_row = 250")
    key = entries(db.execute("EXPLAIN (COSTS) SELECT * FROM t WHERE id = 8")[0][0])[0]
    check(float(key.group(5)) == 1000 + 1 * 250, ("cost_index_row prices the row it hands over", key.group(0)))
    # The paths not taken.
    db.execute("RESET cost_row")
    db.execute("RESET cost_probe")
    db.execute("RESET cost_index_row")
    db.execute("CREATE INDEX tvh ON t USING HASH (v)")

    def paths(q):
        m = entries(db.execute("EXPLAIN (COSTS) " + q)[0][0])[0]
        return m, {(e, n): (c, r) for e, n, c, u, r in rejected(m)}
    m, alt = paths("SELECT * FROM t WHERE g = 7")
    check(m.group(2) == "btree index" and alt[("row scan", None)] == (1000000.0, "costs more"), ("over a scan", alt))
    check(alt[("hash index", "tvh")] == (None, "no condition on its first column"), ("an index unused", alt))
    m, alt = paths("SELECT * FROM t WHERE id = 7 AND g = 3")
    check(m.group(2) == "primary key" and alt[("btree index", "tg")][1] == "costs more" and
          alt[("btree index", "tg")][0] > float(m.group(5)), ("a key over an index", m.group(0)))
    m, alt = paths("SELECT * FROM t WHERE v > 'v5'")
    check(m.group(2) == "row scan" and alt[("hash index", "tvh")] == (None, "a hash index answers only equality"),
          ("a range on a hash index", alt))
    m, alt = paths("SELECT * FROM t WHERE v = 'v5'")
    check(alt.get(("row scan", None), (0, ""))[1] == "costs more", ("an equality on a hash index", m.group(0)))
    check(not rejected(paths("SELECT * FROM t")[0]), "no conditions, nothing rejected")
    m = entries(db.execute("EXPLAIN (COSTS) SELECT * FROM u JOIN t ON t.id = u.t_id WHERE u.w = 3")[0][0])
    alt = {(e, n): (c, r) for e, n, c, u, r in rejected(m[1])}
    check(m[1].group(2) == "primary key" and ("hash join", None) in alt and ("row scan", None) in alt,
          ("a join's paths", m[1].group(0)))
    # With statistics the prices decide between a scan and an index: an
    # equality on an indexed column probes it, until cost_probe prices the
    # probe above reading every row. (A statement prepared before keeps its
    # plan, as PostgreSQL's cached plans do: each text here is new.)
    db.execute("CREATE TABLE c (id INTEGER PRIMARY KEY, category INTEGER, v INTEGER)")
    db.execute("INSERT INTO c SELECT value, value % 100, value FROM generate_series(1, 6000)")
    db.execute("CREATE INDEX c_cat ON c (category)")
    db.execute("ANALYZE c")
    for n, (probe, want) in enumerate((("6400", "INDEX c_cat"), ("10000000", "SCAN TABLE"),
                                      ("6400", "INDEX c_cat"))):
        db.execute("SET cost_probe = " + probe)
        for q in ("SELECT count(*) FROM c WHERE category = 1", "SELECT * FROM c WHERE category = 2"):
            plan = db.execute("EXPLAIN %s -- %d" % (q, n))[0][0]
            check(want in plan, ("cost_probe %s decides" % probe, q, plan))
        check(db.execute("SELECT count(*) FROM c WHERE category = 1 -- %d" % n) == [(60,)],
              ("the rows either way", probe))
    db.execute("RESET cost_probe")
    # The measured crossover: a row through an index costs 3.6 a scan
    # reads, so an index keeping half the rows loses to the scan and one
    # keeping a tenth wins.
    db.execute("CREATE TABLE h (id INTEGER PRIMARY KEY, half INTEGER, tenth INTEGER)")
    db.execute("INSERT INTO h SELECT value, value % 2, value % 10 FROM generate_series(1, 6000)")
    db.execute("CREATE INDEX h_half ON h (half)")
    db.execute("CREATE INDEX h_tenth ON h (tenth)")
    db.execute("ANALYZE h")
    for column, want in (("half", "SCAN TABLE"), ("tenth", "INDEX h_tenth")):
        plan = db.execute("EXPLAIN SELECT count(*) FROM h WHERE %s = 1" % column)[0][0]
        check(want in plan, ("the measured crossover", column, plan))
        check(db.execute("SELECT count(*) FROM h WHERE %s = 1" % column) == [(3000 if column == "half" else 600,)],
              ("the rows either way", column))
    db.close()
    print("explain costs: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
