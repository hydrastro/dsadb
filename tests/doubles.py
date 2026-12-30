#!/usr/bin/env python3
"""DOUBLE PRECISION against sqlite3 REAL: arithmetic, comparisons with exact
types, aggregates, grouping, joins, ordering, math functions and windows.
Floating results compare with a relative tolerance; STDDEV and VARIANCE use
a Python oracle because SQLite has no such aggregates."""
import math
import random
import sqlite3
import statistics
import sys

from windows import Engine


def close(a, b):
    if a is None or b is None:
        return a is b
    if isinstance(a, bool) or isinstance(b, bool):
        return int(a) == int(b)
    if isinstance(a, str) or isinstance(b, str):
        return a == b
    a, b = float(a), float(b)
    return a == b or abs(a - b) <= 1e-12 * max(1.0, abs(a), abs(b))


def check(engine, oracle, sql, oracle_sql=None, counter=[0]):
    actual = engine.run(sql)
    expected = oracle.execute(oracle_sql or sql).fetchall() if not callable(oracle_sql) else oracle_sql()
    ok = isinstance(actual, list) and len(actual) == len(expected) and all(
        len(x) == len(y) and all(close(p, q) for p, q in zip(x, y)) for x, y in zip(actual, expected))
    if not ok:
        if isinstance(actual, list):
            diff = [(x, y) for x, y in zip(actual, expected) if len(x) != len(y) or not all(close(p, q) for p, q in zip(x, y))]
            raise AssertionError("\n".join([sql, "first differences: %r" % (diff[:3],),
                                             "rows: %d vs %d" % (len(actual), len(expected))]))
        raise AssertionError("\n".join([sql, "dsadb:  %r" % (actual,)]))
    counter[0] += 1
    return counter[0]


def main(path):
    rng = random.Random(20261212)
    engine = Engine(path)
    oracle = sqlite3.connect(":memory:")
    schema = "CREATE TABLE t(id INTEGER PRIMARY KEY, x DOUBLE PRECISION, y DOUBLE PRECISION, i INTEGER, g INTEGER)"
    assert engine.run(schema) == []
    oracle.execute(schema.replace("DOUBLE PRECISION", "REAL"))
    rows = []
    for k in range(1, 121):
        x = rng.choice([None, round(rng.uniform(-1000, 1000), rng.randrange(0, 6)), rng.uniform(-1, 1),
                        rng.choice([0.5, 1.5, -2.5, 1e-7, 3.0, 1e15])])
        y = rng.choice([None, rng.uniform(1, 100), float(rng.randrange(1, 50))])
        i = rng.choice([None, rng.randrange(-50, 51)])
        g = rng.randrange(0, 5)
        rows.append((k, x, y, i, g))
        literal = lambda v: "NULL" if v is None else repr(float(v)) if isinstance(v, float) else str(v)
        values = "(%d, %s, %s, %s, %d)" % (k, literal(x), literal(y), literal(i), g)
        values_engine = values.replace("e-0", "e-").replace("e+", "e")
        assert engine.run("INSERT INTO t VALUES " + values_engine) == [], values_engine
        oracle.execute("INSERT INTO t VALUES " + values)
    queries = [
        "SELECT id, x + y, x - i, x * y, x / y, -x, i + 0.5e0 FROM t ORDER BY id",
        "SELECT id, x > y, x = i, x <= 1.5, y BETWEEN 10 AND 20.5e0, x IN (0.5e0, 1.5e0, 3) FROM t ORDER BY id",
        "SELECT SUM(x), AVG(x), MIN(x), MAX(y), COUNT(x), SUM(y * 2) FROM t",
        "SELECT g, SUM(x), AVG(y), MIN(x), MAX(x), COUNT(*) FROM t GROUP BY g ORDER BY g",
        "SELECT ROUND(x, 2), COUNT(*) FROM t GROUP BY ROUND(x, 2) ORDER BY 1 LIMIT 20",
        "SELECT id, x FROM t WHERE x IS NOT NULL ORDER BY x DESC, id LIMIT 15",
        "SELECT DISTINCT y FROM t WHERE y < 30 ORDER BY y",
        "SELECT a.id, b.id FROM t a JOIN t b ON a.y = b.y AND a.id < b.id ORDER BY 1, 2",
        "SELECT a.id, b.id FROM t a JOIN t b ON a.x = b.i ORDER BY 1, 2",
        "SELECT id, SQRT(y), CASE WHEN x < 1000 THEN EXP(x / 1000) END, LN(y), LOG10(y), SIN(x), COS(y), TAN(x / 1000), ATAN(x), ATAN2(x, y) FROM t ORDER BY id",
        "SELECT id, DEGREES(x), RADIANS(y), CASE WHEN ABS(x) <= 1000 THEN ASIN(x / 1000) END, ACOS(y / 100), POWER(y, 0.5), POWER(y, 2) FROM t ORDER BY id",
        "SELECT id, ABS(x), SIGN(x), FLOOR(x), CEIL(x), ROUND(x), ROUND(x, 3), TRUNC(x) FROM t ORDER BY id",
        "SELECT id, CAST(x AS TEXT) = CAST(x AS TEXT), CAST(i AS DOUBLE) / 3, CAST('2.5e2' AS DOUBLE) FROM t ORDER BY id",
        "SELECT id, SUM(x) OVER (ORDER BY id ROWS 3 PRECEDING), AVG(y) OVER (PARTITION BY g), "
        "MAX(x) OVER (ORDER BY y RANGE BETWEEN 5.5 PRECEDING AND 2.25 FOLLOWING) FROM t ORDER BY id",
        "SELECT id, COUNT(*) OVER (ORDER BY x RANGE BETWEEN 100.5e0 PRECEDING AND CURRENT ROW) FROM t ORDER BY id",
        "SELECT g, COALESCE(MAX(x), 0), GREATEST(1.5e0, g), LEAST(2, y) FROM t GROUP BY g, y ORDER BY 1, 2, 3, 4",
        "SELECT x FROM t WHERE x > 0 UNION SELECT y FROM t WHERE y > 90 ORDER BY 1",
        "SELECT id, CASE WHEN x > 0 THEN x ELSE y END FROM t ORDER BY id",
    ]
    oracle_rewrite = {
        # ROUND(x) takes a tie to the even integer, as PostgreSQL's.
        "SELECT id, ABS(x), SIGN(x), FLOOR(x), CEIL(x), ROUND(x), ROUND(x, 3), TRUNC(x) FROM t ORDER BY id":
            "SELECT id, ABS(x), SIGN(x), FLOOR(x), CEIL(x), CASE WHEN x - CAST(x AS INTEGER) IN (0.5, -0.5) "
            "THEN 2 * ROUND(x / 2.0) ELSE ROUND(x) END, ROUND(x, 3), TRUNC(x) FROM t ORDER BY id",
        "SELECT id, CAST(x AS TEXT) = CAST(x AS TEXT), CAST(i AS DOUBLE) / 3, CAST('2.5e2' AS DOUBLE) FROM t ORDER BY id":
            "SELECT id, CASE WHEN x IS NULL THEN NULL ELSE 1 END, CAST(i AS REAL) / 3, 250.0 FROM t ORDER BY id",
        "SELECT g, COALESCE(MAX(x), 0), GREATEST(1.5e0, g), LEAST(2, y) FROM t GROUP BY g, y ORDER BY 1, 2, 3, 4":
            "SELECT g, COALESCE(MAX(x), 0), MAX(1.5, g), CASE WHEN y IS NULL THEN 2 ELSE MIN(2, y) END FROM t GROUP BY g, y ORDER BY 1, 2, 3, 4",
        "SELECT id, SQRT(y), CASE WHEN x < 1000 THEN EXP(x / 1000) END, LN(y), LOG10(y), SIN(x), COS(y), TAN(x / 1000), ATAN(x), ATAN2(x, y) FROM t ORDER BY id":
            "SELECT id, SQRT(y), CASE WHEN x < 1000 THEN EXP(x / 1000) END, LN(y), LOG10(y), SIN(x), COS(y), TAN(x / 1000), ATAN(x), ATAN2(x, y) FROM t ORDER BY id",
    }
    compared = 0
    for sql in queries:
        compared = check(engine, oracle, sql, oracle_rewrite.get(sql))

    def statistic(func, values):
        values = [v for v in values if v is not None]
        try:
            return func(values)
        except statistics.StatisticsError:
            return None

    def stats_oracle():
        result = []
        for g in range(5):
            xs = [r[1] for r in rows if r[4] == g]
            ys = [r[2] for r in rows if r[4] == g]
            result.append((g, statistic(statistics.stdev, xs), statistic(statistics.variance, xs),
                           statistic(statistics.pstdev, ys), statistic(statistics.pvariance, ys)))
        return result
    compared = check(engine, oracle,
        "SELECT g, STDDEV(x), VARIANCE(x), STDDEV_POP(y), VAR_POP(y) FROM t GROUP BY g ORDER BY g", stats_oracle)
    compared = check(engine, oracle, "SELECT STDDEV_SAMP(x) FROM t WHERE id = 1",
                     lambda: [(None,)])
    compared = check(engine, oracle, "SELECT VAR_SAMP(DISTINCT g), STDDEV_POP(i) FROM t",
                     lambda: [(statistics.variance(range(5)),
                               statistics.pstdev([r[3] for r in rows if r[3] is not None]))])
    for sql, code in [
        ("SELECT SQRT(-1)", -6), ("SELECT LN(0)", -6), ("SELECT 1e308 * 10", -6),
        ("SELECT 1.5e0 / 0", -6), ("SELECT CAST('abc' AS DOUBLE)", -5), ("SELECT CAST('nan' AS DOUBLE)", -5),
        ("SELECT CAST(1e40 AS DECIMAL(38,0))", -6), ("SELECT CAST(3e9 AS INTEGER)", -6),
        ("SELECT ASIN(2)", -6), ("SELECT POWER(-8, 0.5)", -6), ("SELECT 1e400", -6),
        ("SELECT STDDEV('a')", -5), ("CREATE TABLE f(x FLOAT(54))", -6),
    ]:
        result = engine.run(sql)
        assert isinstance(result, tuple) and result[1] == code, (sql, result)
    assert engine.run("SELECT CAST(2.5e0 AS INTEGER), CAST(-2.5e0 AS INTEGER), CAST(1e18 AS BIGINT)") == \
        [(3, -3, 10**18)], engine.run("SELECT CAST(2.5e0 AS INTEGER), CAST(-2.5e0 AS INTEGER), CAST(1e18 AS BIGINT)")
    assert engine.run("SELECT CAST(0.1e0 AS TEXT), CAST(1e21 AS TEXT), CAST(-0e0 AS TEXT), CAST(1.0e0 / 3 AS TEXT)") == \
        [("0.1", "1e+21", "0", "0.3333333333333333")]
    assert engine.run("SELECT typeof(1e0), typeof(1.5), typeof(PI())") == [("double", "decimal", "double")]
    print("DOUBLE PRECISION queries compared with SQLite: %d" % compared)
    assert engine.lib.db_close(engine.db) == 0


if __name__ == "__main__":
    main(sys.argv[1])
