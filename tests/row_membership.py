#!/usr/bin/env python3
"""Row-valued IN subqueries against sqlite3, and EXTRACT fields and CAST
to VARCHAR(n)/CHAR(n) against Python.

(a, b) IN (query) and NOT IN compare rows under three-valued logic: TRUE
for an equal row, UNKNOWN when only rows with NULLs could equal, else
FALSE. Random tables with NULLs and duplicates are compared with SQLite's
row values, plain and correlated, in WHERE and in the select list."""
import datetime
import random
import sqlite3
import sys

from windows import Engine


def cell(rng):
    return "NULL" if rng.random() < 0.2 else str(rng.randint(0, 4))


def membership(engine, rng):
    oracle = sqlite3.connect(":memory:")
    checked = 0
    for round_ in range(60):
        for name in ("t", "s"):
            engine.run("DROP TABLE IF EXISTS %s" % name)
            oracle.execute("DROP TABLE IF EXISTS %s" % name)
        for sql in ("CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c INTEGER)",
                    "CREATE TABLE s(x INTEGER, y INTEGER, z INTEGER)"):
            engine.run(sql)
            oracle.execute(sql)
        for i in range(rng.randint(0, 12)):
            sql = "INSERT INTO t VALUES (%d, %s, %s, %s)" % (i, cell(rng), cell(rng), cell(rng))
            engine.run(sql)
            oracle.execute(sql)
        for _ in range(rng.randint(0, 12)):
            sql = "INSERT INTO s VALUES (%s, %s, %s)" % (cell(rng), cell(rng), cell(rng))
            engine.run(sql)
            oracle.execute(sql)
        for _ in range(20):
            neg = rng.choice(["", "NOT "])
            filt = rng.choice(["", " WHERE z IS NOT NULL", " WHERE x > 1", " WHERE z = t.c",
                               " WHERE x IS NOT NULL AND y IS NOT NULL"])
            row, cols = rng.choice([("(a, b)", "x, y"), ("(b, a)", "x, y"), ("(a, b, c)", "x, y, z"),
                                    ("(a + 1, c)", "x, z"), ("(a, 2)", "x, y")])
            query = "SELECT %s FROM s%s" % (cols, filt)
            if rng.random() < 0.5:
                sql = "SELECT id, %s %sIN (%s) FROM t ORDER BY id" % (row, neg, query)
            else:
                sql = "SELECT id FROM t WHERE %s %sIN (%s) ORDER BY id" % (row, neg, query)
            mine = engine.run(sql)
            theirs = [tuple(None if v is None else bool(v) if j else v for j, v in enumerate(r))
                      for r in oracle.execute(sql).fetchall()]
            assert mine == theirs, (round_, sql, mine, theirs)
            checked += 1
    return checked


def extract(engine, rng):
    checked = 0
    epoch = datetime.datetime(1970, 1, 1)
    for _ in range(300):
        moment = datetime.datetime(rng.randint(1, 9999), rng.randint(1, 12), rng.randint(1, 28),
                                   rng.randint(0, 23), rng.randint(0, 59), rng.randint(0, 59),
                                   rng.choice([0, rng.randint(0, 999999)]))
        literal = "TIMESTAMP '%04d-%02d-%02d %02d:%02d:%02d.%06d'" % (
            moment.year, moment.month, moment.day, moment.hour, moment.minute, moment.second, moment.microsecond)
        row = engine.run("SELECT EXTRACT(DOW FROM %s), EXTRACT(DECADE FROM %s), EXTRACT(CENTURY FROM %s), "
                         "EXTRACT(MILLENNIUM FROM %s), EXTRACT(MILLISECONDS FROM %s), EXTRACT(EPOCH FROM %s)"
                         % ((literal,) * 6))[0]
        delta = moment - epoch
        expected_epoch = delta.days * 86400 + delta.seconds + delta.microseconds / 1e6
        expected = (moment.isoweekday() % 7, moment.year // 10, (moment.year + 99) // 100,
                    (moment.year + 999) // 1000, moment.second * 1000 + moment.microsecond / 1000.0)
        assert row[:4] == expected[:4], (literal, row, expected)
        assert abs(float(row[4]) - expected[4]) < 1e-9, (literal, row, expected)
        assert str(row[5]) == "%.6f" % expected_epoch or abs(float(row[5]) - expected_epoch) < 1e-3, (literal, row)
        checked += 1
    return checked


def casts(engine, rng):
    checked = 0
    for _ in range(300):
        text = "".join(rng.choice(["a", "b", " ", "é", "中"]) for _ in range(rng.randint(0, 8)))
        n = rng.randint(1, 6)
        literal = "'%s'" % text.replace("'", "''")
        varchar, char = engine.run("SELECT CAST(%s AS VARCHAR(%d)), CAST(%s AS CHAR(%d)) || '|'"
                                   % (literal, n, literal, n))[0]
        assert varchar == text[:n], (text, n, varchar)
        assert char == text[:n].ljust(n) + "|", (text, n, char)
        checked += 1
    return checked


def main(path):
    rng = random.Random(20261214)
    engine = Engine(path)
    rows = membership(engine, rng)
    fields = extract(engine, rng)
    texts = casts(engine, rng)
    print("row membership queries compared: %d; EXTRACT moments: %d; character casts: %d" % (rows, fields, texts))


if __name__ == "__main__":
    main(sys.argv[1])
