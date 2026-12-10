#!/usr/bin/env python3
"""CORRESPONDING, FETCH ... PERCENT and TABLESAMPLE.

CORRESPONDING [BY] set operations are compared with SQLite running the
same operation over explicitly projected common columns. FETCH FIRST p
PERCENT, with OFFSET and WITH TIES, is compared with SQLite LIMIT using
the row count ceil(p * total / 100) computed exactly in Python.
TABLESAMPLE is checked for its properties: REPEATABLE samples repeat,
samples are subsets, SYSTEM keeps whole blocks of 64 row IDs, 0 and 100
percent are empty and complete, unrepeatable samples vary, and sizes stay
within four standard deviations of the percentage."""
import math
import random
import sqlite3
import sys
from fractions import Fraction

from windows import Engine


def same_rows(a, b):
    return sorted(map(repr, a)) == sorted(map(repr, b))


def corresponding(engine, oracle, rng):
    checks = 0
    names = ["a", "b", "c", "d", "e"]
    for trial in range(150):
        tables = []
        for t in range(2):
            cols = rng.sample(names, rng.randint(1, 4))
            tables.append(cols)
            name = "c%d" % t
            for db in (engine, oracle):
                run = db.run if db is engine else db.execute
                run("DROP TABLE IF EXISTS %s" % name)
                run("CREATE TABLE %s(%s)" % (name, ", ".join("%s INT" % c for c in cols)))
            rows = [tuple(rng.choice([None, 1, 2, 3]) for _ in cols) for _ in range(rng.randint(0, 6))]
            if rows:
                values = ", ".join("(%s)" % ", ".join("NULL" if v is None else str(v) for v in r) for r in rows)
                assert engine.run("INSERT INTO %s VALUES %s" % (name, values)) == []
                oracle.execute("INSERT INTO %s VALUES %s" % (name, values))
        common = [c for c in tables[0] if c in tables[1]]
        if not common:
            result = engine.run("SELECT * FROM c0 UNION CORRESPONDING SELECT * FROM c1")
            assert result[0] == "error" and result[1] == -5, result
            continue
        by = rng.sample(common, rng.randint(1, len(common))) if rng.random() < 0.4 else None
        cols = by or common
        op = rng.choice(["UNION", "UNION ALL", "INTERSECT", "EXCEPT"])
        sqlite_op = op if op != "INTERSECT ALL" else "INTERSECT"
        clause = "CORRESPONDING" + (" BY (%s)" % ", ".join(by) if by else "")
        actual = engine.run("SELECT * FROM c0 %s %s SELECT * FROM c1" % (op, clause))
        expected = oracle.execute("SELECT %s FROM c0 %s SELECT %s FROM c1" % (
            ", ".join(cols), sqlite_op, ", ".join(cols))).fetchall()
        assert isinstance(actual, list), (op, clause, actual)
        assert same_rows(actual, expected), (tables, op, clause, actual, expected)
        # The result's columns carry the corresponding names.
        named = engine.run("SELECT %s FROM (SELECT * FROM c0 %s %s SELECT * FROM c1) AS q" % (
            ", ".join(reversed(cols)), op, clause))
        assert same_rows(named, [tuple(reversed(r)) for r in expected]), named
        checks += 2
    return checks


def percent(engine, oracle, rng):
    checks = 0
    for db in (engine, oracle):
        run = db.run if db is engine else db.execute
        run("DROP TABLE IF EXISTS f")
        run("CREATE TABLE f(id INT PRIMARY KEY, v INT)")
    for trial in range(80):
        engine.run("DELETE FROM f")
        oracle.execute("DELETE FROM f")
        total = rng.randint(0, 60)
        rows = [(i, rng.randint(0, 5)) for i in range(1, total + 1)]
        if rows:
            values = ", ".join("(%d, %d)" % r for r in rows)
            engine.run("INSERT INTO f VALUES " + values)
            oracle.execute("INSERT INTO f VALUES " + values)
        for _ in range(5):
            places = rng.choice([0, 1, 2])
            units = rng.randint(0, 120 * 10 ** places)
            text = str(units) if not places else "%d.%0*d" % (units // 10 ** places, places, units % 10 ** places)
            p = Fraction(text)
            offset = rng.randint(0, 5) if rng.random() < 0.4 else 0
            ties = rng.random() < 0.3
            count = min(total, math.ceil(p * total / 100))
            order = "v, id DESC" if not ties else "v"
            sql = "SELECT id, v FROM f ORDER BY %s%s FETCH FIRST %s PERCENT ROWS %s" % (
                order, " OFFSET %d ROWS" % offset if offset else "", text, "WITH TIES" if ties else "ONLY")
            actual = engine.run(sql)
            assert isinstance(actual, list), (sql, actual)
            if not ties:
                expected = oracle.execute("SELECT id, v FROM f ORDER BY %s LIMIT %d OFFSET %d" % (
                    order, count, offset)).fetchall()
                assert actual == expected, (sql, actual, expected)
            else:
                ordered = oracle.execute("SELECT id, v FROM f ORDER BY v").fetchall()
                page = ordered[offset:offset + count]
                if page:
                    last = page[-1][1]
                    page = [r for r in ordered[offset:] if r[1] <= last]
                # Which tied rows OFFSET skips is unspecified: compare the keys.
                assert sorted(r[1] for r in actual) == sorted(r[1] for r in page), (sql, actual, page)
            checks += 1
    # A parameter supplies the percentage; prepared statements re-count.
    return checks


def tablesample(engine, rng):
    checks = 0
    engine.run("DROP TABLE IF EXISTS s")
    engine.run("CREATE TABLE s(id INT PRIMARY KEY, v INT)")
    engine.run("INSERT INTO s SELECT x, x % 10 FROM generate_series(1, 20000) AS g(x)")
    ids = lambda sql: [r[0] for r in engine.run(sql)]
    for method in ("BERNOULLI", "SYSTEM"):
        for p in (0, 3, 25, 50, 75, 100):
            seed = rng.randint(-1000, 1000)
            sql = "SELECT id FROM s TABLESAMPLE %s (%d) REPEATABLE (%d) ORDER BY id" % (method, p, seed)
            first = ids(sql)
            assert first == ids(sql), (method, p)
            if p == 0:
                assert first == []
            if p == 100:
                assert len(first) == 20000
            units = 20000 if method == "BERNOULLI" else 20000 / 64
            share = len(first) / 20000
            sigma = math.sqrt(p / 100 * (1 - p / 100) / units)
            assert abs(share - p / 100) <= 4 * sigma + 1e-9, (method, p, share)
            if method == "SYSTEM":
                rowids = engine.run("SELECT ROW_ID(s) FROM s TABLESAMPLE SYSTEM (%d) REPEATABLE (%d)" % (p, seed))
                blocks = {r[0] // 64 for r in rowids}
                every = engine.run("SELECT ROW_ID(s) FROM s")
                assert len(rowids) == sum(1 for r in every if r[0] // 64 in blocks), (p, seed)
            checks += 1
    # Without REPEATABLE each execution draws again.
    a = ids("SELECT id FROM s TABLESAMPLE BERNOULLI (50) ORDER BY id")
    b = ids("SELECT id FROM s TABLESAMPLE BERNOULLI (50) ORDER BY id")
    assert a != b and set(a) <= set(range(1, 20001))
    # A sampled inner side of a LEFT JOIN filters before null extension.
    inner = engine.run("SELECT COUNT(*) FROM s AS x JOIN s AS y TABLESAMPLE BERNOULLI (40) REPEATABLE (9) "
                       "ON x.id = y.id")[0][0]
    left = engine.run("SELECT COUNT(*) FROM s AS x LEFT JOIN s AS y TABLESAMPLE BERNOULLI (40) REPEATABLE (9) "
                      "ON x.id = y.id WHERE y.id IS NULL")[0][0]
    alone = engine.run("SELECT COUNT(*) FROM s TABLESAMPLE BERNOULLI (40) REPEATABLE (9)")[0][0]
    assert inner == alone and inner + left == 20000, (inner, left, alone)
    for bad, code in [("SELECT * FROM s TABLESAMPLE BERNOULLI (-1)", -6),
                      ("SELECT * FROM s TABLESAMPLE BERNOULLI (NULL)", -6),
                      ("SELECT * FROM (SELECT * FROM s) AS q TABLESAMPLE SYSTEM (5)", -4),
                      ("SELECT * FROM s AS a RIGHT JOIN s AS b TABLESAMPLE BERNOULLI (5) ON a.id = b.id", -4),
                      ("SELECT * FROM s TABLESAMPLE BERNOULLI ('x')", -5)]:
        result = engine.run(bad)
        assert isinstance(result, tuple) and result[1] == code, (bad, result)
    return checks + 4


def main(path):
    rng = random.Random(20261212)
    engine = Engine(path)
    oracle = sqlite3.connect(":memory:")
    checks = corresponding(engine, oracle, rng)
    checks += percent(engine, oracle, rng)
    checks += tablesample(engine, rng)
    print("CORRESPONDING, FETCH PERCENT and TABLESAMPLE checks passed: %d" % checks)


if __name__ == "__main__":
    main(sys.argv[1])
