#!/usr/bin/env python3
"""WITH RECURSIVE against sqlite3: series, graphs with cycles, trees,
multiple recursive arms, body limits and error cases. Results without a
final ORDER BY compare as multisets."""
import collections
import random
import sqlite3
import sys

from windows import Engine


def check(engine, oracle, sql, oracle_sql=None, ordered=None, counter=[0]):
    actual = engine.run(sql)
    expected = oracle.execute(oracle_sql or sql).fetchall()
    if isinstance(actual, tuple):
        raise AssertionError((sql, actual))
    actual = [tuple(int(v) if hasattr(v, "as_tuple") else v for v in row) for row in actual]
    if ordered is None:
        ordered = " ORDER BY " in sql.upper().rsplit(")", 1)[-1]
    same = actual == expected if ordered else collections.Counter(actual) == collections.Counter(expected)
    if not same:
        raise AssertionError("\n".join([sql, "dsadb:  %r" % (actual,), "sqlite: %r" % (expected,)]))
    counter[0] += 1
    return counter[0]


def main(path):
    rng = random.Random(20261211)
    engine = Engine(path)
    oracle = sqlite3.connect(":memory:")
    setup = [
        "CREATE TABLE edges(src INTEGER, dst INTEGER)",
        "CREATE TABLE emp(id INTEGER PRIMARY KEY, name TEXT, boss INTEGER)",
        "CREATE TABLE nums(x INTEGER)",
    ]
    for sql in setup:
        assert engine.run(sql) == [], sql
        oracle.execute(sql)
    names = ["ada", "bob", "cy", "dee", "eve", "fay", "gus", "hal", "ivy", "jo", "kim", "lu"]
    for i, name in enumerate(names, 1):
        boss = "NULL" if i == 1 else str(rng.randrange(1, i))
        sql = "INSERT INTO emp VALUES (%d, '%s', %s)" % (i, name, boss)
        assert engine.run(sql) == []
        oracle.execute(sql)
    for x in (3, 9, 27, 4):
        engine.run("INSERT INTO nums VALUES (%d)" % x)
        oracle.execute("INSERT INTO nums VALUES (%d)" % x)
    fixed = [
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 50) SELECT n FROM r ORDER BY n",
        "WITH RECURSIVE r(n) AS (VALUES (1) UNION ALL SELECT n * 2 FROM r WHERE n < 1000) SELECT SUM(n), COUNT(*) FROM r",
        "WITH RECURSIVE f(n, v) AS (SELECT 1, 1 UNION ALL SELECT n + 1, v * (n + 1) FROM f WHERE n < 10) SELECT n, v FROM f ORDER BY n",
        "WITH RECURSIVE fib(a, b) AS (VALUES (0, 1) UNION ALL SELECT b, a + b FROM fib WHERE b < 1000000) SELECT a FROM fib ORDER BY a",
        "WITH RECURSIVE s(i, str) AS (SELECT 1, 'a' UNION ALL SELECT i + 1, str || SUBSTR('xyz', 1 + i % 3, 1) FROM s WHERE i < 12) SELECT i, str FROM s ORDER BY i",
        "WITH RECURSIVE chain(id, name, path, depth) AS (SELECT id, name, name, 0 FROM emp WHERE boss IS NULL "
        "UNION ALL SELECT e.id, e.name, c.path || '/' || e.name, c.depth + 1 FROM emp e JOIN chain c ON e.boss = c.id) "
        "SELECT id, path, depth FROM chain ORDER BY id",
        "WITH RECURSIVE up(id, boss) AS (SELECT id, boss FROM emp WHERE id = 12 UNION ALL "
        "SELECT e.id, e.boss FROM emp e, up WHERE e.id = up.boss) SELECT id FROM up ORDER BY id",
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n * 2 FROM r WHERE n < 200 UNION ALL SELECT n * 3 FROM r WHERE n < 200) "
        "SELECT n, COUNT(*) FROM r GROUP BY n ORDER BY n",
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION SELECT n * 2 FROM r WHERE n < 200 UNION SELECT n * 3 FROM r WHERE n < 200) "
        "SELECT n FROM r ORDER BY n",
        "WITH RECURSIVE cnt(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM cnt LIMIT 25) SELECT SUM(x), MAX(x) FROM cnt",
        "WITH RECURSIVE cnt(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM cnt LIMIT 10 OFFSET 3) SELECT x FROM cnt ORDER BY x",
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 6) "
        "SELECT a.n, b.n FROM r a JOIN r b ON b.n = a.n + 1 ORDER BY a.n",
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 8), sq AS (SELECT n * n AS v FROM r) "
        "SELECT SUM(v) FROM sq",
        "WITH RECURSIVE r(n) AS (SELECT MIN(x) FROM nums UNION ALL SELECT n + 1 FROM r WHERE n < (SELECT MAX(x) FROM nums)) "
        "SELECT COUNT(*) FROM r",
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n IN (SELECT x - 1 FROM nums) OR n < 3) "
        "SELECT n FROM r ORDER BY n",
        "WITH RECURSIVE x AS (SELECT 1 AS v UNION ALL SELECT 2) SELECT v FROM x ORDER BY v",
        "WITH RECURSIVE x(v) AS (SELECT 1) SELECT v FROM x",
        "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 30) "
        "SELECT n % 4 AS k, COUNT(*), SUM(n) FROM r GROUP BY n % 4 ORDER BY k",
        "SELECT (WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 9) SELECT SUM(n) FROM r)",
        "SELECT x FROM nums WHERE x IN (WITH RECURSIVE p(v) AS (SELECT 1 UNION ALL SELECT v * 3 FROM p WHERE v < 100) SELECT v FROM p) ORDER BY x",
        "SELECT a.id, b.id FROM emp a, emp b WHERE b.boss = a.id ORDER BY 1, 2",
        "SELECT a.name, b.x, c.name FROM emp a, nums b, emp c WHERE c.id = a.id + 1 AND b.x < 5 ORDER BY 1, 2",
        "SELECT COUNT(*) FROM emp a, emp b, nums n LEFT JOIN nums m ON m.x = n.x * 3",
        "SELECT e.name, s.v FROM emp e, (SELECT 2 AS v) s WHERE e.id = s.v",
    ]
    compared = 0
    for sql in fixed:
        compared = check(engine, oracle, sql)
    for _ in range(40):
        nodes = rng.randrange(3, 14)
        for target in (engine, oracle):
            if target is engine:
                assert engine.run("DELETE FROM edges") == []
            else:
                oracle.execute("DELETE FROM edges")
        values = ", ".join("(%d, %d)" % (rng.randrange(nodes), rng.randrange(nodes))
                           for _ in range(rng.randrange(1, nodes * 2)))
        assert engine.run("INSERT INTO edges VALUES " + values) == []
        oracle.execute("INSERT INTO edges VALUES " + values)
        start = rng.randrange(nodes)
        compared = check(engine, oracle,
            "WITH RECURSIVE reach(n) AS (SELECT %d UNION SELECT e.dst FROM edges e JOIN reach r ON e.src = r.n) "
            "SELECT n FROM reach" % start)
        compared = check(engine, oracle,
            "WITH RECURSIVE walk(n, d) AS (SELECT %d, 0 UNION ALL SELECT e.dst, w.d + 1 FROM walk w JOIN edges e "
            "ON e.src = w.n WHERE w.d < 4) SELECT n, d FROM walk" % start)
        compared = check(engine, oracle,
            "WITH RECURSIVE dist(n, d) AS (SELECT %d, 0 UNION SELECT e.dst, d.d + 1 FROM dist d JOIN edges e "
            "ON e.src = d.n WHERE d.d < %d) SELECT n, MIN(d) FROM dist GROUP BY n" % (start, nodes))
        # Arms that join the working table to tables: written either way
        # round, comma joins, LEFT JOIN and further joins after it.
        compared = check(engine, oracle,
            "WITH RECURSIVE reach(n) AS (SELECT %d UNION SELECT e.dst FROM edges e, reach r WHERE e.src = r.n "
            "AND e.dst <> %d) SELECT n FROM reach" % (start, rng.randrange(nodes)))
        compared = check(engine, oracle,
            "WITH RECURSIVE reach(n, k) AS (SELECT %d, 0 UNION SELECT f.dst, r.k + 1 FROM reach r JOIN edges e "
            "ON e.src = r.n JOIN edges f ON f.src = e.dst WHERE r.k < 5) SELECT n, k FROM reach" % start)
        compared = check(engine, oracle,
            "WITH RECURSIVE reach(n, m) AS (SELECT %d, 0 UNION SELECT e.dst, COALESCE(m.x, -1) FROM reach r "
            "JOIN edges e ON e.src = r.n LEFT JOIN nums m ON m.x = e.dst + 2) SELECT n, m FROM reach" % start)
        compared = check(engine, oracle,
            "WITH RECURSIVE reach(n) AS (SELECT %d UNION SELECT (r.n + m.x) %% %d FROM nums m CROSS JOIN reach r) "
            "SELECT n FROM reach" % (start, nodes))
        compared = check(engine, oracle,
            "WITH RECURSIVE reach(n) AS (SELECT %d UNION ALL SELECT e.dst FROM edges AS e INNER JOIN reach "
            "ON reach.n = e.src LIMIT %d) SELECT COUNT(*) FROM reach" % (start, rng.randrange(1, 30)))
        compared = check(engine, oracle,
            "WITH RECURSIVE reach(n) AS (SELECT src FROM edges WHERE dst = %d UNION SELECT e.dst FROM edges e "
            "JOIN reach r ON e.src = r.n UNION SELECT r.n + 100 FROM reach r WHERE r.n < 100) "
            "SELECT n FROM reach" % start)
    # A long chain: the queue grows while the arm reads it.
    assert engine.run("DELETE FROM edges") == []
    oracle.execute("DELETE FROM edges")
    for first in range(0, 3000, 500):
        values = ", ".join("(%d, %d)" % (k, k + 1) for k in range(first, first + 500))
        assert engine.run("INSERT INTO edges VALUES " + values) == []
        oracle.execute("INSERT INTO edges VALUES " + values)
    assert engine.run("INSERT INTO edges VALUES (3000, 0)") == []
    oracle.execute("INSERT INTO edges VALUES (3000, 0)")
    for start in (0, 1500, 2999):
        compared = check(engine, oracle,
            "WITH RECURSIVE reach(n) AS (SELECT %d UNION SELECT e.dst FROM edges e JOIN reach r ON e.src = r.n) "
            "SELECT COUNT(*), SUM(n), MIN(n), MAX(n) FROM reach" % start)
        compared = check(engine, oracle,
            "WITH RECURSIVE reach(n, d) AS (SELECT %d, 0 UNION ALL SELECT e.dst, d + 1 FROM edges e JOIN reach r "
            "ON e.src = r.n WHERE d < 2500) SELECT COUNT(*), MAX(d) FROM reach" % start)
    for sql, code in [
        ("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r UNION SELECT n FROM r) SELECT * FROM r", -4),
        ("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n FROM r ORDER BY 1) SELECT * FROM r", -4),
        ("WITH RECURSIVE r(n) AS (SELECT 1 INTERSECT SELECT n FROM r) SELECT * FROM r", -4),
        ("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 0.5 FROM r WHERE n < 3) SELECT * FROM r", -5),
        ("WITH RECURSIVE r(n) AS (SELECT NULL UNION ALL SELECT 1 FROM r) SELECT * FROM r", -5),
        ("WITH RECURSIVE r(n) AS (SELECT n FROM r UNION ALL SELECT 1) SELECT * FROM r", -7),
        ("WITH r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r) SELECT * FROM r", -7),
        ("WITH RECURSIVE r(a, b) AS (SELECT 1 UNION ALL SELECT a FROM r) SELECT * FROM r", -3),
        ("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r) SELECT * FROM r", -3),
    ]:
        result = engine.run(sql)
        assert isinstance(result, tuple) and result[1] == code, (sql, result)
    print("recursive queries compared with SQLite: %d" % compared)
    assert engine.lib.db_close(engine.db) == 0


if __name__ == "__main__":
    main(sys.argv[1])
