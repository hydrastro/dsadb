#!/usr/bin/env python3
"""LATERAL derived tables against equivalent sqlite3 queries.

SQLite has no LATERAL, so each query has a rewrite: top-N per row becomes a
ROW_NUMBER() filter, per-row aggregates become correlated scalar
subqueries, LEFT JOIN LATERAL ... ON TRUE becomes a LEFT JOIN, and
projections of outer values become plain expressions."""
import random
import sqlite3
import sys

from windows import Engine, same

SCHEMA = ["CREATE TABLE c(id INTEGER PRIMARY KEY, g INTEGER, name TEXT)",
          "CREATE TABLE o(id INTEGER PRIMARY KEY, cid INTEGER, amount INTEGER, note TEXT)"]


def rows_equal(a, b):
    return len(a) == len(b) and all(len(x) == len(y) and all(same(p, q) for p, q in zip(x, y))
                                    for x, y in zip(a, b))


def cases(rng):
    k = rng.randint(1, 3)
    lo = rng.randint(-5, 30)
    yield ("SELECT c.id, t.id, t.amount FROM c, LATERAL (SELECT o.id, o.amount FROM o WHERE o.cid = c.id "
           "ORDER BY o.amount DESC, o.id LIMIT %d) AS t ORDER BY c.id, t.amount DESC, t.id" % k,
           "SELECT c.id, r.id, r.amount FROM c JOIN (SELECT id, cid, amount, ROW_NUMBER() OVER "
           "(PARTITION BY cid ORDER BY amount DESC, id) AS rn FROM o) AS r ON r.cid = c.id AND r.rn <= %d "
           "ORDER BY c.id, r.amount DESC, r.id" % k)
    yield ("SELECT c.id, t.id FROM c LEFT JOIN LATERAL (SELECT o.id FROM o WHERE o.cid = c.id AND o.amount > %d "
           "ORDER BY o.id LIMIT 1) AS t ON TRUE ORDER BY c.id" % lo,
           "SELECT c.id, (SELECT o.id FROM o WHERE o.cid = c.id AND o.amount > %d ORDER BY o.id LIMIT 1) "
           "FROM c ORDER BY c.id" % lo)
    yield ("SELECT c.id, s.total, s.n FROM c CROSS JOIN LATERAL (SELECT SUM(o.amount) AS total, COUNT(*) AS n "
           "FROM o WHERE o.cid = c.id AND o.amount >= %d) AS s ORDER BY c.id" % lo,
           "SELECT c.id, (SELECT SUM(o.amount) FROM o WHERE o.cid = c.id AND o.amount >= %d), "
           "(SELECT COUNT(*) FROM o WHERE o.cid = c.id AND o.amount >= %d) FROM c ORDER BY c.id" % (lo, lo))
    yield ("SELECT c.id, x.v FROM c JOIN LATERAL (SELECT c.id * %d + c.g AS v) AS x ON x.v > %d ORDER BY c.id" % (k, lo),
           "SELECT c.id, c.id * %d + c.g FROM c WHERE c.id * %d + c.g > %d ORDER BY c.id" % (k, k, lo))
    yield ("SELECT c.g, COUNT(*), SUM(t.amount) FROM c, LATERAL (SELECT o.amount FROM o WHERE o.cid = c.id) AS t "
           "GROUP BY c.g ORDER BY c.g",
           "SELECT c.g, COUNT(*), SUM(o.amount) FROM c JOIN o ON o.cid = c.id GROUP BY c.g ORDER BY c.g")
    yield ("SELECT c.id, t.name FROM c, LATERAL (SELECT d.name FROM c AS d WHERE d.g = c.g AND d.id < c.id) AS t "
           "ORDER BY c.id, t.name",
           "SELECT c.id, d.name FROM c JOIN c AS d ON d.g = c.g AND d.id < c.id ORDER BY c.id, d.name")
    yield ("SELECT c.id, t.note FROM c, LATERAL (SELECT o.note || c.name AS note FROM o WHERE o.cid = c.id) AS t "
           "WHERE t.note IS NOT NULL ORDER BY c.id, t.note",
           "SELECT c.id, o.note || c.name FROM c JOIN o ON o.cid = c.id WHERE o.note || c.name IS NOT NULL "
           "ORDER BY c.id, 2")


def main(path):
    checks = 0
    for sort_memory in (0, 1):
        rng = random.Random(20261212 + sort_memory)
        engine = Engine(path, sort_memory)
        for round_ in range(25):
            oracle = sqlite3.connect(":memory:")
            engine.run("DROP TABLE IF EXISTS c")
            engine.run("DROP TABLE IF EXISTS o")
            for sql in SCHEMA:
                assert engine.run(sql) == [], sql
                oracle.execute(sql)
            for i in range(1, rng.randint(1, 12)):
                sql = "INSERT INTO c VALUES (%d, %d, %s)" % (
                    i, rng.randint(1, 3), "NULL" if rng.random() < 0.1 else "'%s'" % rng.choice(["a", "b", "cc", "d"]))
                assert engine.run(sql) == [], sql
                oracle.execute(sql)
            for i in range(1, rng.randint(1, 40)):
                sql = "INSERT INTO o VALUES (%d, %s, %s, %s)" % (
                    i, rng.randint(1, 12), "NULL" if rng.random() < 0.1 else rng.randint(-10, 40),
                    "NULL" if rng.random() < 0.2 else "'%s'" % rng.choice(["x", "yy", "z"]))
                assert engine.run(sql) == [], sql
                oracle.execute(sql)
            for mine, theirs in cases(rng):
                actual = engine.run(mine)
                expected = oracle.execute(theirs).fetchall()
                assert rows_equal(actual, expected), (mine, actual, expected)
                checks += 1
    print("LATERAL queries compared with SQLite rewrites: %d" % checks)


if __name__ == "__main__":
    main(sys.argv[1])
