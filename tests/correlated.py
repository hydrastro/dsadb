#!/usr/bin/env python3
"""Correlated subqueries against sqlite3: scalar, EXISTS and IN forms in
select lists, WHERE, HAVING and ORDER BY, two levels of nesting, grouped
outer queries, and UPDATE/DELETE/RETURNING. Unordered results compare as
multisets; queries ending in ORDER BY must match in order."""
import collections
import random
import sqlite3
import sys

from windows import Engine


def normal(rows):
    return [tuple(int(v) if hasattr(v, "as_tuple") else int(v) if isinstance(v, bool) else v
                  for v in row) for row in rows]


def top_level(sql):
    depth, out = 0, []
    for ch in sql:
        depth += ch == "("
        if not depth:
            out.append(ch)
        depth -= ch == ")"
    return "".join(out).upper()


def check(engine, oracle, sql, counter=[0]):
    actual = engine.run(sql)
    expected = oracle.execute(sql).fetchall()
    if isinstance(actual, tuple):
        raise AssertionError((sql, actual))
    actual = normal(actual)
    if " ORDER BY " in top_level(sql):
        same = actual == expected
    else:
        same = collections.Counter(actual) == collections.Counter(expected)
    if not same:
        raise AssertionError("\n".join([sql, "dsadb:  %r" % (actual,), "sqlite: %r" % (expected,)]))
    counter[0] += 1
    return counter[0]


SCALARS = [
    "(SELECT COUNT(*) FROM u WHERE u.t_id = t.id)",
    "(SELECT SUM(x) FROM u WHERE u.t_id = t.id)",
    "(SELECT MAX(label) FROM u WHERE u.t_id = t.id AND u.x > t.b)",
    "(SELECT label FROM u WHERE u.k = t.id)",
    "(SELECT label FROM u WHERE u.t_id = t.id ORDER BY x DESC, k LIMIT 1)",
    "(SELECT COUNT(*) FROM u WHERE u.x BETWEEN t.a - 5 AND t.a + 5)",
    "(SELECT MIN(x) FROM u WHERE u.label = t.g)",
    "(SELECT COUNT(*) FROM t AS t2 WHERE t2.g = t.g AND t2.id < t.id)",
    "(SELECT COUNT(*) FROM u WHERE u.t_id = t.id AND EXISTS (SELECT 1 FROM t AS t3 WHERE t3.id = u.k AND t3.a > t.a))",
    "(SELECT SUM(x) FROM u WHERE u.t_id IN (SELECT id FROM t AS t2 WHERE t2.g = t.g))",
    "COALESCE((SELECT MAX(x) FROM u WHERE u.t_id = t.id), -1) + t.a",
]
PREDICATES = [
    "EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id)",
    "NOT EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id AND u.x > %d)",
    "t.a > (SELECT AVG(x) FROM u WHERE u.t_id = t.id)",
    "t.id IN (SELECT t_id FROM u WHERE u.x > t.b)",
    "t.a NOT IN (SELECT x FROM u WHERE u.t_id = t.id)",
    "t.b IN (SELECT x FROM u WHERE u.label = t.g OR u.t_id = t.id)",
    "(SELECT COUNT(*) FROM u WHERE u.t_id = t.id) >= %d",
    "EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id AND NOT EXISTS (SELECT 1 FROM t AS t2 WHERE t2.id = u.k AND t2.a < t.a))",
    "t.g = (SELECT MIN(g) FROM t AS t2 WHERE t2.b = t.b)",
]


def setup(engine, oracle, rng):
    statements = [
        "CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, g TEXT)",
        "CREATE TABLE u(k INTEGER PRIMARY KEY, t_id INTEGER, x INTEGER, label TEXT)",
    ]
    words = ["ant", "bee", "cat", "dog", "eel", None]
    for i in range(1, 61):
        a = "NULL" if rng.random() < 0.1 else str(rng.randint(-20, 40))
        b = "NULL" if rng.random() < 0.1 else str(rng.randint(0, 30))
        g = rng.choice(words)
        statements.append("INSERT INTO t VALUES (%d, %s, %s, %s)" % (i, a, b, "NULL" if g is None else "'%s'" % g))
    for k in range(1, 121):
        t_id = "NULL" if rng.random() < 0.08 else str(rng.randint(1, 70))
        x = "NULL" if rng.random() < 0.08 else str(rng.randint(-10, 35))
        label = rng.choice(words)
        statements.append("INSERT INTO u VALUES (%d, %s, %s, %s)" % (k, t_id, x, "NULL" if label is None else "'%s'" % label))
    for sql in statements:
        assert engine.run(sql) == [], sql
        oracle.execute(sql)


def fill(rng, text):
    while "%d" in text:
        text = text.replace("%d", str(rng.randint(0, 30)), 1)
    return text


def main(path):
    rng = random.Random(20261212)
    engine = Engine(path)
    oracle = sqlite3.connect(":memory:")
    setup(engine, oracle, rng)
    count = 0
    for scalar in SCALARS:
        count = check(engine, oracle, "SELECT t.id, %s FROM t" % scalar)
        bound = "'b'" if "label" in scalar.split("FROM")[0] else "1"
        count = check(engine, oracle, "SELECT t.id FROM t WHERE %s > %s ORDER BY t.id" % (scalar, bound))
        count = check(engine, oracle, "SELECT t.id, %s AS v FROM t ORDER BY v, t.id" % scalar)
    for predicate in PREDICATES:
        for _ in range(3):
            text = fill(rng, predicate)
            count = check(engine, oracle, "SELECT t.id, t.a FROM t WHERE %s" % text)
            count = check(engine, oracle, "SELECT t.id FROM t WHERE NOT (%s) AND t.a > %d" % (text, rng.randint(-10, 20)))
    grouped = [
        "SELECT g, COUNT(*), (SELECT COUNT(*) FROM u WHERE u.label = t.g) FROM t GROUP BY g",
        "SELECT g FROM t GROUP BY g HAVING COUNT(*) > (SELECT COUNT(*) FROM u WHERE u.label = t.g) / 4",
        "SELECT g, SUM((SELECT COUNT(*) FROM u WHERE u.t_id = t.id)) FROM t GROUP BY g",
        "SELECT t.id, u.k FROM t JOIN u ON u.t_id = t.id WHERE u.x = (SELECT MAX(x) FROM u AS u2 WHERE u2.t_id = t.id)",
        "SELECT t.id, (SELECT COUNT(*) FROM u WHERE u.t_id = t.id) FROM t "
        "WHERE (SELECT COUNT(*) FROM u WHERE u.t_id = t.id) > 1 ORDER BY 2 DESC, 1",
        "SELECT DISTINCT (SELECT COUNT(*) FROM u WHERE u.t_id = t.id) FROM t",
        "SELECT t.id, (SELECT label FROM u WHERE u.k = t.id) || '-' || "
        "COALESCE((SELECT label FROM u WHERE u.k = t.id + 60), '?') FROM t",
    ]
    for sql in grouped:
        count = check(engine, oracle, sql)
    # Writes: both engines must leave the same tables and return the same rows.
    writes = [
        "UPDATE t SET a = (SELECT COUNT(*) FROM u WHERE u.t_id = t.id) WHERE t.id % 3 = 0",
        "UPDATE t SET b = b + 1 WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id AND u.x > t.b)",
        "DELETE FROM u WHERE x > (SELECT a FROM t WHERE t.id = u.t_id)",
        "UPDATE u SET label = (SELECT g FROM t WHERE t.id = u.t_id) WHERE k % 4 = 1 "
        "RETURNING k, label, (SELECT COUNT(*) FROM t WHERE t.g = u.label)",
        "DELETE FROM t WHERE NOT EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id) RETURNING id",
    ]
    for sql in writes:
        actual = engine.run(sql)
        expected = oracle.execute(sql).fetchall()
        assert not isinstance(actual, tuple), (sql, actual)
        assert collections.Counter(normal(actual)) == collections.Counter(expected), (sql, actual, expected)
        for table in ("t", "u"):
            count = check(engine, oracle, "SELECT * FROM %s" % table)
    # A derived table reads the queries around its FROM clause (7.6).
    for sql in ("SELECT id FROM t WHERE EXISTS (SELECT 1 FROM (SELECT * FROM u WHERE u.t_id = t.id) AS d)",
                "SELECT id, (SELECT SUM(x) FROM (SELECT x FROM u WHERE u.t_id = t.id) AS d) FROM t",
                "SELECT id, (SELECT COUNT(*) FROM u, (SELECT t.a AS v) AS d WHERE u.x > d.v) FROM t"):
        count = check(engine, oracle, sql)
    errors = [
        ("SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.missing)", "unknown column"),
        # but not the FROM items beside it.
        ("SELECT id FROM t, (SELECT * FROM u WHERE u.t_id = t.id) AS d", "unknown column"),
        ("SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.label = t.a)", "different types"),
    ]
    for sql, fragment in errors:
        result = engine.run(sql)
        assert isinstance(result, tuple) and fragment in result[2], (sql, result)
    # Result types that depend on outer references settle when the outer query is typed.
    for sql in ("SELECT id, (SELECT t.a) FROM t ORDER BY id",
                "SELECT id, (SELECT t.a * 2 + MAX(u.x) FROM u WHERE u.t_id = t.id) FROM t ORDER BY id",
                "SELECT id FROM t WHERE (SELECT t.a + 1) > 3 ORDER BY id"):
        count = check(engine, oracle, sql)
    # ... of any numeric type: a product, a quotient or a negation of an
    # outer column that is no integer.
    for sql in ("CREATE TABLE w(id INTEGER PRIMARY KEY, r DOUBLE PRECISION)",
                "INSERT INTO w VALUES (1, 1.5), (2, -2.25), (3, NULL)"):
        assert engine.run(sql) == [], sql
        oracle.execute(sql)
    for sql in ("SELECT id, (SELECT w.r * w.r) FROM w ORDER BY id",
                "SELECT id, (SELECT -w.r), (SELECT w.r / 2), (SELECT 3 * w.r FROM t WHERE t.id = 2) FROM w ORDER BY id",
                "SELECT id FROM w WHERE (SELECT w.r * 2) > 0 ORDER BY id"):
        count = check(engine, oracle, sql)
    print("correlated subqueries compared with SQLite: %d, error cases: %d" % (count, len(errors)))


if __name__ == "__main__":
    main(sys.argv[1])
