#!/usr/bin/env python3
"""Hybrid hash grouping and the bounded DISTINCT filter against sqlite3.

GROUP BY without ordered or DISTINCT aggregates hashes groups while they fit
the sort memory budget and sorts the rest; a sorted DISTINCT first drops
repeats it finds in a bounded set. Random grouped and DISTINCT queries run
under budgets from a few bytes (everything spills) to unbounded, on
resident tables, joins and paged snapshots, and must return what SQLite
returns, also with HAVING, ORDER BY, LIMIT and window functions.

Usage: grouping_budget.py DSADB_MODULE.so DSADB_CLI
"""
import importlib.util
import os
import random
import sqlite3
import subprocess
import sys
import tempfile


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def canonical(rows):
    out = []
    for row in rows:
        cells = []
        for v in row:
            if isinstance(v, float):
                v = round(v, 3)
            elif hasattr(v, "as_tuple"):
                v = round(float(v), 3)
            elif isinstance(v, bool):
                v = int(v)
            cells.append(v)
        out.append(tuple(cells))
    return out


def same(a, b, ordered=False):
    a, b = canonical(a), canonical(b)
    if ordered:
        return a == b
    return sorted(map(repr, a)) == sorted(map(repr, b))


COLUMNS = "id INTEGER PRIMARY KEY, g INTEGER, h INTEGER, v INTEGER, s VARCHAR(12), t VARCHAR(12)"


def rows(rng, n):
    out = []
    for i in range(n):
        out.append((i, rng.choice([None, 0, 1, 2, 3, 4]), rng.randrange(60),
                    None if rng.random() < 0.1 else rng.randrange(-50, 50),
                    None if rng.random() < 0.1 else "w%d" % rng.randrange(25),
                    rng.choice(["", "a", "bb", "ccc", None, "dddd"])))
    return out


def queries(rng):
    keys = rng.choice([["g"], ["h"], ["s"], ["g", "s"], ["h", "t"], ["s || t"], ["v % 7", "g"], ["id"],
                       ["LOWER(s)"], ["t", "g", "h"]])
    aggregates = rng.sample(["COUNT(*)", "COUNT(v)", "SUM(v)", "MIN(v)", "MAX(v)", "MIN(s)", "MAX(t)",
                             "AVG(v)", "MAX(s || t)", "SUM(v) FILTER (WHERE g > 1)"], rng.randint(1, 4))
    having = rng.choice(["", " HAVING COUNT(*) > 1", " HAVING MIN(v) < 0", " HAVING MAX(s) IS NOT NULL"])
    select = ", ".join(keys + aggregates)
    sql = "SELECT %s FROM t GROUP BY %s%s" % (select, ", ".join(keys), having)
    ordered = rng.random() < 0.4
    if ordered:
        positions = ", ".join(str(i + 1) for i in range(len(keys) + len(aggregates)))
        sql += " ORDER BY " + positions
        if rng.random() < 0.5:
            sql += " LIMIT %d OFFSET %d" % (rng.randint(0, 30), rng.randint(0, 5))
    return sql, ordered


def lite(sql):
    return sql.replace("SUM(v) FILTER (WHERE g > 1)", "SUM(CASE WHEN g > 1 THEN v END)")


def grouping(dsadb, rng):
    checks = 0
    data = rows(rng, 900)
    oracle = sqlite3.connect(":memory:")
    oracle.execute("CREATE TABLE t (%s)" % COLUMNS)
    oracle.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?)", data)
    for budget in (None, 0, 1, 200, 2048, 16384, 1 << 20):
        db = dsadb.connect() if budget is None else dsadb.connect(sort_memory=budget)
        db.execute("CREATE TABLE t (%s)" % COLUMNS)
        db.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?)", data)
        for trial in range(80):
            sql, ordered = queries(rng)
            got = db.execute(sql)
            want = oracle.execute(lite(sql)).fetchall()
            assert same(got, want, ordered), (budget, sql, got[:5], want[:5])
            checks += 1
        # Grouped input from a join, windows over groups, streaming with LIMIT.
        for sql, ordered in (
                ("SELECT a.g, b.h % 5, COUNT(*), MAX(a.s) FROM t AS a JOIN t AS b ON a.h = b.h "
                 "GROUP BY a.g, b.h % 5", False),
                ("SELECT g, SUM(v), RANK() OVER (ORDER BY SUM(v), g) FROM t GROUP BY g", False),
                ("SELECT s, COUNT(*) FROM t GROUP BY s LIMIT 7", None),
                ("SELECT DISTINCT s, g FROM t", False),
                ("SELECT DISTINCT t, LOWER(s) FROM t ORDER BY 1, 2", True),
                ("SELECT DISTINCT v % 9, s || t FROM t ORDER BY 2, 1 LIMIT 20", True),
                ("SELECT g FROM t UNION SELECT h FROM t", False),
                ("SELECT DISTINCT g, COUNT(*) OVER (PARTITION BY g) FROM t", False),
                ("SELECT DISTINCT h % 12, g IS NULL FROM t", False)):
            got = db.execute(sql)
            want = oracle.execute(sql).fetchall()
            if ordered is None:
                full = oracle.execute(sql.replace(" LIMIT 7", "")).fetchall()
                assert len(got) == min(7, len(full)) and set(got) <= set(full), (budget, sql)
            else:
                assert same(got, want, ordered), (budget, sql, got[:5], want[:5])
            checks += 1
    # Budgets where the DISTINCT set fills while the output still fits in
    # memory: repeats past the set must still go.
    for budget in range(128, 6144, 64):
        db = dsadb.connect(sort_memory=budget)
        db.execute("CREATE TABLE t (%s)" % COLUMNS)
        db.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?)", data[:300])
        for sql in ("SELECT DISTINCT h % 13 FROM t", "SELECT DISTINCT g, h % 4, s IS NULL FROM t"):
            got = db.execute(sql)
            assert len(got) == len(set(got)), (budget, sql, len(got), len(set(got)))
            assert same(got, oracle.execute(sql.replace("FROM t", "FROM t WHERE id < 300")).fetchall()), (budget, sql)
            checks += 1
    return checks


def paged(dsadb, cli, rng):
    checks = 0
    data = rows(rng, 1500)
    oracle = sqlite3.connect(":memory:")
    oracle.execute("CREATE TABLE t (%s)" % COLUMNS)
    oracle.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?)", data)
    with tempfile.TemporaryDirectory() as directory:
        script = os.path.join(directory, "load.sql")
        snapshot = os.path.join(directory, "t.snap")
        with open(script, "w") as f:
            f.write("CREATE TABLE t (%s);\n" % COLUMNS)
            for row in data:
                f.write("INSERT INTO t VALUES (%s);\n" % ", ".join(
                    "NULL" if v is None else "'%s'" % v if isinstance(v, str) else str(v) for v in row))
        with open(script) as f:
            out = subprocess.run([cli, "--save", snapshot], stdin=f, capture_output=True)
        assert out.returncode == 0, out.stderr
        for budget in (300, 4096, 1 << 20):
            db = dsadb.connect(snapshot=snapshot, sort_memory=budget)
            for trial in range(40):
                sql, ordered = queries(rng)
                got = db.execute(sql)
                want = oracle.execute(lite(sql)).fetchall()
                assert same(got, want, ordered), (budget, sql, got[:5], want[:5])
                checks += 1
            for sql in ("SELECT DISTINCT s, t FROM t", "SELECT DISTINCT s || t, g FROM t",
                        "SELECT DISTINCT LOWER(s), h % 3 FROM t ORDER BY 1, 2"):
                assert same(db.execute(sql), oracle.execute(sql).fetchall(), "ORDER" in sql), (budget, sql)
                checks += 1
            db.close()
    return checks


def main():
    dsadb = load(sys.argv[1])
    rng = random.Random(880)
    counts = (grouping(dsadb, rng), paged(dsadb, sys.argv[2], rng))
    print("grouping under budgets: %d resident, %d paged queries" % counts)


if __name__ == "__main__":
    main()
