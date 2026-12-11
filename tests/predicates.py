#!/usr/bin/env python3
"""OVERLAPS, the UNIQUE predicate and ABS of intervals.

OVERLAPS is compared with a Python model of SQL:2023 8.14 under
three-valued logic, over random DATE, TIME and TIMESTAMP periods given as
two ends in either order or as a start and an interval, NULLs included.
UNIQUE (query) is compared with Python over random tables, plain and
correlated: true when no two rows without NULLs are equal."""
import datetime
import random
import sys

from windows import Engine


def gt(a, b):
    return None if a is None or b is None else a > b


def ge(a, b):
    return None if a is None or b is None else a >= b


def eq(a, b):
    return None if a is None or b is None else a == b


def ne(a, b):
    return None if a is None or b is None else a != b


def and3(a, b):
    if a is False or b is False:
        return False
    return None if a is None or b is None else True


def or3(a, b):
    if a is True or b is True:
        return True
    return None if a is None or b is None else False


def not3(a):
    return None if a is None else not a


def model(d1, e1, d2, e2):
    def period(d, e):
        if d is None or (e is not None and e < d):
            return e, d
        return d, e
    s1, t1 = period(d1, e1)
    s2, t2 = period(d2, e2)
    return or3(or3(and3(gt(s1, s2), not3(and3(ge(s1, t2), ge(t1, t2)))),
                   and3(gt(s2, s1), not3(and3(ge(s2, t1), ge(t2, t1))))),
               and3(eq(s1, s2), or3(ne(t1, t2), eq(t1, t2))))


def literal(kind, value):
    if value is None:
        return "CAST(NULL AS %s)" % kind
    if kind == "DATE":
        return "DATE '%s'" % value.isoformat()
    if kind == "TIME":
        return "TIME '%s'" % value.strftime("%H:%M:%S")
    return "TIMESTAMP '%s'" % value.strftime("%Y-%m-%d %H:%M:%S")


def random_point(rng, kind):
    if rng.random() < 0.1:
        return None
    if kind == "DATE":
        return datetime.date(2020, 1, 1) + datetime.timedelta(days=rng.randint(0, 12))
    if kind == "TIME":
        return datetime.time(rng.randint(8, 12), rng.choice([0, 30]), 0)
    return datetime.datetime(2020, 1, 1, 8) + datetime.timedelta(hours=rng.randint(0, 12) * 6)


def random_end(rng, kind, start):
    """An end point, or an interval with the point it reaches."""
    if rng.random() < 0.4:
        if kind == "DATE":
            days = rng.randint(-5, 5)
            reach = None if start is None else start + datetime.timedelta(days=days)
            return "INTERVAL '%d' DAY" % days, reach
        if kind == "TIME":
            minutes = rng.choice([-90, -30, 0, 30, 60, 120])
            reach = None
            if start is not None:
                full = datetime.datetime.combine(datetime.date(2020, 1, 1), start) + datetime.timedelta(minutes=minutes)
                reach = full.time()
            return "INTERVAL '%d' MINUTE" % minutes, reach
        hours = rng.choice([-18, -6, 0, 6, 12, 30])
        reach = None if start is None else start + datetime.timedelta(hours=hours)
        return "INTERVAL '%d' HOUR" % hours, reach
    value = random_point(rng, kind)
    return literal(kind, value), value


def overlaps(engine, rng):
    checks = 0
    for kind in ("DATE", "TIME", "TIMESTAMP"):
        for _ in range(1500):
            d1, d2 = random_point(rng, kind), random_point(rng, kind)
            e1_sql, e1 = random_end(rng, kind, d1)
            e2_sql, e2 = random_end(rng, kind, d2)
            sql = "SELECT (%s, %s) OVERLAPS (%s, %s)" % (literal(kind, d1), e1_sql, literal(kind, d2), e2_sql)
            result = engine.run(sql)
            expected = model(d1, e1, d2, e2)
            assert result == [(expected,)], (sql, result, expected)
            checks += 1
    # Rows of a table and a join.
    assert engine.run("CREATE TABLE booking (id INTEGER PRIMARY KEY, room INTEGER, s DATE, e DATE)") == []
    rows = []
    for i in range(1, 41):
        s = datetime.date(2021, 3, 1) + datetime.timedelta(days=rng.randint(0, 20))
        e = s + datetime.timedelta(days=rng.randint(0, 5))
        rows.append((i, rng.randint(1, 4), s, None if rng.random() < 0.1 else e))
    assert engine.run("INSERT INTO booking VALUES " + ", ".join(
        "(%d, %d, %s, %s)" % (i, r, literal("DATE", s), literal("DATE", e)) for i, r, s, e in rows)) == []
    got = engine.run("SELECT a.id, b.id FROM booking a JOIN booking b ON a.room = b.room AND a.id < b.id "
                     "WHERE (a.s, a.e) OVERLAPS (b.s, b.e) ORDER BY 1, 2")
    expected = sorted((a[0], b[0]) for a in rows for b in rows
                      if a[1] == b[1] and a[0] < b[0] and model(a[2], a[3], b[2], b[3]) is True)
    assert got == expected, (got, expected)
    checks += 1
    for bad, code in [("SELECT (1, 2) OVERLAPS (3, 4)", -5),
                      ("SELECT (DATE '2020-01-01', TIME '10:00:00') OVERLAPS (DATE '2020-01-01', DATE '2020-01-02')", -5),
                      ("SELECT (DATE '2020-01-01', DATE '2020-01-02', DATE '2020-01-03') OVERLAPS (1, 2, 3)", -4),
                      ("SELECT (DATE '2020-01-01', DATE '2020-01-02') OVERLAPS DATE '2020-01-01'", -4)]:
        result = engine.run(bad)
        assert isinstance(result, tuple) and result[1] == code, (bad, result)
        checks += 1
    return checks


def unique(engine, rng):
    checks = 0
    for trial in range(120):
        engine.run("DROP TABLE IF EXISTS u")
        assert engine.run("CREATE TABLE u (g INTEGER, a INTEGER, b TEXT)") == []
        rows = [(rng.randint(1, 4), rng.choice([None, 1, 2, 3]), rng.choice([None, "x", "y"]))
                for _ in range(rng.randint(0, 9))]
        if rows:
            assert engine.run("INSERT INTO u VALUES " + ", ".join(
                "(%d, %s, %s)" % (g, "NULL" if a is None else a, "NULL" if b is None else "'%s'" % b)
                for g, a, b in rows)) == []

        def is_unique(values):
            seen = [v for v in values if None not in v]
            return len(seen) == len(set(seen))

        cols = rng.choice([["a"], ["b"], ["a", "b"], ["g", "a"]])
        index = {"g": 0, "a": 1, "b": 2}
        got = engine.run("SELECT UNIQUE (SELECT %s FROM u)" % ", ".join(cols))
        assert got == [(is_unique([tuple(r[index[c]] for c in cols) for r in rows]),)], (rows, cols, got)
        got = engine.run("SELECT g, UNIQUE (SELECT %s FROM u AS v WHERE v.g = u.g) FROM u GROUP BY g ORDER BY g"
                         % ", ".join(cols))
        expected = [(g, is_unique([tuple(r[index[c]] for c in cols) for r in rows if r[0] == g]))
                    for g in sorted({r[0] for r in rows})]
        assert got == expected, (rows, cols, got, expected)
        got = engine.run("SELECT COUNT(*) FROM u WHERE NOT UNIQUE (SELECT b FROM u AS v WHERE v.g <> u.g)")
        expected = sum(1 for r in rows if not is_unique([(x[2],) for x in rows if x[0] != r[0]]))
        assert got == [(expected,)], (rows, got, expected)
        checks += 3
    return checks


def interval_abs(engine):
    cases = [("ABS(INTERVAL '-3' DAY)", "3 00:00:00"), ("ABS(INTERVAL '3:30' HOUR TO MINUTE)", "03:30:00"),
             ("ABS(INTERVAL '-1-2' YEAR TO MONTH)", "1-2"), ("ABS(INTERVAL '0' SECOND)", "00:00:00"),
             ("ABS(-INTERVAL '0.5' SECOND)", "00:00:00.5"), ("ABS(CAST(NULL AS INTERVAL MONTH))", None)]
    for expr, expected in cases:
        got = engine.run("SELECT %s" % expr)
        assert got == [(expected,)], (expr, got)
    got = engine.run("SELECT ABS(TIMESTAMP '2020-01-01 00:00:00' - TIMESTAMP '2020-01-03 12:00:00')")
    assert got == [("2 12:00:00",)], got
    return len(cases) + 1


def main(path):
    rng = random.Random(20261214)
    engine = Engine(path)
    checks = overlaps(engine, rng) + unique(engine, rng) + interval_abs(engine)
    print("OVERLAPS, UNIQUE and interval ABS checks passed: %d" % checks)


if __name__ == "__main__":
    main(sys.argv[1])
