#!/usr/bin/env python3
"""Other databases' date and time functions.

SQLite: date, time, datetime, julianday, unixepoch and strftime with their
modifiers, every query of tests/dates_sqlite.txt (hand-written cases, then
seeded random ones, under three time zones) giving SQLite's answer; with
a Python whose SQLite is as new as the corpus's, seeded random queries
are compared with it as well. MySQL: WEEK and YEARWEEK in their eight
modes, INTERVAL n unit (and the compound units), DATE and TIME of a
datetime. Oracle: TRUNC of datetimes by its formats. SQL Server: DATEPART
and DATENAME. Then the same through a table, a view and a reopened
database.

Usage: dialect_dates.py DSADB_MODULE.so
"""
import ast
import importlib.util
import os
import random
import sys
import tempfile

CHECKS = [0]
HERE = os.path.dirname(os.path.abspath(__file__))


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def same(want, got):
    """SQLite's answer and ours, floats to nine places."""
    if isinstance(want, float) and isinstance(got, float):
        return round(want, 9) == round(got, 9)
    if isinstance(want, int) and not isinstance(want, bool) and isinstance(got, (int, float)):
        return float(got) == want
    return want == got


def sqlite_corpus(dsadb):
    db = dsadb.connect()
    zone = None
    with open(os.path.join(HERE, "dates_sqlite.txt")) as f:
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            z, query, answer = line.rstrip("\n").split("\t")
            if z != zone:
                db.execute("SET TIME ZONE '%s'" % z)
                zone = z
            want = ast.literal_eval(answer)
            try:
                got = db.execute(query)[0][0]
            except dsadb.Error as e:
                got = "ERR " + e.sqlstate
            CHECKS[0] += 1
            assert same(want, got), (z, query, want, got)


def sqlite_random(dsadb):
    """Seeded random queries against Python's own SQLite, when it is as
    new as the corpus's (3.53: ceiling, floor, subsec and its day count
    for years before 1)."""
    try:
        import sqlite3
    except ImportError:
        return 0
    if sqlite3.sqlite_version_info < (3, 53, 0):
        return 0
    rng = random.Random(53)
    lite = sqlite3.connect(":memory:")
    db = dsadb.connect()
    db.execute("SET TIME ZONE 'UTC'")
    count = 0

    def two(a, b):
        return "%02d" % rng.randint(a, b)

    for _ in range(1500):
        y = rng.choice([1, 1970, 2000, 2024, 9999, rng.randint(1, 9999), -rng.randint(1, 4713)])
        d = "%s%04d-%s-%s" % ("-" if y < 0 else "", abs(y), two(1, 12), two(1, 31))
        if rng.random() < 0.5:
            d += " %s:%s:%s" % (two(0, 23), two(0, 59), two(0, 59))
        mods = []
        for _ in range(rng.randint(0, 3)):
            mods.append(rng.choice([
                "'%+d days'" % rng.randint(-400, 400), "'%+d months'" % rng.randint(-30, 30),
                "'%+d years'" % rng.randint(-20, 20), "'start of month'", "'start of year'",
                "'weekday %d'" % rng.randint(0, 6), "'floor'", "'ceiling'", "'%+.2f hours'" % rng.uniform(-50, 50)]))
        f = rng.choice(["date", "datetime", "julianday", "unixepoch", "strftime"])
        args = ["'%s'" % d] + mods
        if f == "strftime":
            args = ["'%Y %j %W %u %w %s %J %H:%M:%f'"] + args
        query = "SELECT %s(%s)" % (f, ", ".join(args))
        try:
            want = lite.execute(query).fetchone()[0]
        except sqlite3.Error:
            continue
        try:
            got = db.execute(query)[0][0]
        except dsadb.Error as e:
            got = "ERR " + e.sqlstate
        CHECKS[0] += 1
        count += 1
        assert same(want, got), (query, want, got)
    return count


# Each case: an expression and its value's text, or ERR and the SQLSTATE.
CASES = [
    # MySQL's WEEK and YEARWEEK (the manual's examples, then the modes).
    ("WEEK(DATE '2008-02-20')", "7"), ("WEEK(DATE '2008-02-20', 0)", "7"), ("WEEK(DATE '2008-02-20', 1)", "8"),
    ("WEEK(DATE '2008-12-31', 1)", "53"), ("WEEK(DATE '2000-01-01', 0)", "0"), ("WEEK(DATE '2000-01-01', 2)", "52"),
    ("YEARWEEK(DATE '1987-01-01')", "198652"), ("WEEK('2008-02-20', 1)", "8"), ("WEEK('2024-12-30', 3)", "1"),
    ("YEARWEEK('2024-12-30', 3)", "202501"), ("WEEK('2024-12-30', 7)", "53"), ("YEARWEEK('2021-01-01', 1)", "202053"),
    ("WEEK(DATE '2021-01-01', 4)", "0"), ("WEEK(DATE '2021-01-01', 5)", "0"), ("WEEK(DATE '2021-01-01', 6)", "53"),
    # MySQL's INTERVAL n unit.
    ("DATE_ADD(DATE '2024-01-31', INTERVAL 1 MONTH)", "2024-02-29"),
    ("DATE_SUB(DATE '2024-03-31', INTERVAL 1 MONTH)", "2024-02-29"),
    ("DATE_ADD(TIMESTAMP '2024-01-31 10:00:00', INTERVAL '1 2' DAY_HOUR)", "2024-02-01 12:00:00"),
    ("TIMESTAMP '2024-01-31 10:00:00' + INTERVAL 90 MINUTE", "2024-01-31 11:30:00"),
    ("DATE_ADD(DATE '2024-01-15', INTERVAL 1 QUARTER)", "2024-04-15"),
    ("DATE_ADD(TIMESTAMP '2024-01-31 10:00:00', INTERVAL 1500000 MICROSECOND)", "2024-01-31 10:00:01.5"),
    ("DATE_ADD(DATE '2024-01-31', INTERVAL '1-2' YEAR_MONTH)", "2025-03-31"),
    ("DATE_ADD(DATE '2024-01-31', INTERVAL 2 WEEK)", "2024-02-14"),
    ("DATE(TIMESTAMP '2024-05-17 10:20:30')", "2024-05-17"), ("TIME(TIMESTAMP '2024-05-17 10:20:30')", "10:20:30"),
    # Oracle's TRUNC of datetimes.
    ("TRUNC(DATE '2024-05-17', 'MM')", "2024-05-01"), ("TRUNC(DATE '2024-05-17', 'YEAR')", "2024-01-01"),
    ("TRUNC(DATE '2024-05-17', 'Q')", "2024-04-01"), ("TRUNC(DATE '2024-05-17', 'IW')", "2024-05-13"),
    ("TRUNC(DATE '2024-05-17', 'WW')", "2024-05-13"), ("TRUNC(DATE '2024-05-17', 'W')", "2024-05-15"),
    ("TRUNC(DATE '2024-05-17', 'DAY')", "2024-05-12"), ("TRUNC(DATE '2024-05-17', 'CC')", "2001-01-01"),
    ("TRUNC(DATE '2024-05-17', 'SCC')", "2001-01-01"), ("TRUNC(DATE '2024-05-17', 'IYYY')", "2024-01-01"),
    ("TRUNC(DATE '2021-01-02', 'IYYY')", "2019-12-30"),
    ("TRUNC(TIMESTAMP '2024-05-17 10:20:30', 'HH')", "2024-05-17 10:00:00"),
    ("TRUNC(TIMESTAMP '2024-05-17 10:20:30', 'MI')", "2024-05-17 10:20:00"),
    ("TRUNC(TIMESTAMP '2024-05-17 10:20:30')", "2024-05-17 00:00:00"), ("TRUNC(3.789, 1)", "3.7"),
    ("TRUNC(DATE '2024-05-17', 'XX')", "ERR 22007"),
    # SQL Server's DATEPART and DATENAME (the reference's example, without
    # its seventh fractional digit).
    ("DATEPART(year, '2007-10-30 12:15:32.123456')", "2007"),
    ("DATEPART(quarter, '2007-10-30 12:15:32.123456')", "4"),
    ("DATEPART(month, '2007-10-30 12:15:32.123456')", "10"),
    ("DATEPART(dayofyear, '2007-10-30 12:15:32.123456')", "303"),
    ("DATEPART(day, '2007-10-30 12:15:32.123456')", "30"), ("DATEPART(week, '2007-10-30 12:15:32.123456')", "44"),
    ("DATEPART(weekday, '2007-10-30 12:15:32.123456')", "3"), ("DATEPART(hour, '2007-10-30 12:15:32.123456')", "12"),
    ("DATEPART(minute, '2007-10-30 12:15:32.123456')", "15"),
    ("DATEPART(second, '2007-10-30 12:15:32.123456')", "32"),
    ("DATEPART(millisecond, '2007-10-30 12:15:32.123456')", "123"),
    ("DATEPART(microsecond, '2007-10-30 12:15:32.123456')", "123456"),
    ("DATEPART(nanosecond, '2007-10-30 12:15:32.123456')", "123456000"),
    ("DATEPART(iso_week, '2007-10-30 12:15:32.123456')", "44"),
    ("DATEPART(tzoffset, TIMESTAMPTZ '2007-10-30 12:15:32+05:10')", "310"),
    ("DATEPART(yy, DATE '2007-10-30')", "2007"), ("DATEPART(qq, DATE '2007-10-30')", "4"),
    ("DATEPART(dw, DATE '2007-10-30')", "3"), ("DATEPART(wk, DATE '2007-10-30')", "44"),
    ("DATEPART(isowk, DATE '2007-10-30')", "44"), ("DATEPART(week, DATE '2024-01-06')", "1"),
    ("DATEPART(week, DATE '2024-01-07')", "2"), ("DATEPART(week, DATE '2023-12-31')", "53"),
    ("DATEPART(iso_week, DATE '2021-01-03')", "53"), ("DATEPART(hour, CAST('10:20:30' AS TIME))", "10"),
    ("DATEPART(year, CAST('10:20:30' AS TIME))", "1900"), ("DATENAME(month, '2007-10-30')", "October"),
    ("DATENAME(weekday, '2007-10-30')", "Tuesday"), ("DATENAME(year, '2007-10-30')", "2007"),
    ("DATENAME(tzoffset, TIMESTAMPTZ '2007-10-30 12:15:32-05:10')", "-05:10"),
    ("DATENAME(dw, DATE '2024-05-19')", "Sunday"),
    # PostgreSQL's format stays PostgreSQL's.
    ("format('%s-%s', 1, 2)", "1-2"),
]


def cases(dsadb):
    db = dsadb.connect()
    db.execute("SET TIME ZONE 'Europe/Rome'")
    for expression, want in CASES:
        try:
            got = db.execute("SELECT CAST((%s) AS TEXT)" % expression)[0][0]
        except dsadb.Error as e:
            got = "ERR " + e.sqlstate
        check(got, want, expression)
    # A column named interval is still a column.
    db.execute("CREATE TABLE spans (interval INTEGER)")
    db.execute("INSERT INTO spans VALUES (5)")
    check(db.execute("SELECT interval + 1 FROM spans")[0][0], 6, "column named interval")


def reopened(dsadb):
    """A view's dialect functions through a reopened database."""
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "db")
        db = dsadb.connect(live=path)
        db.execute("CREATE TABLE moments (at TIMESTAMP, n DECIMAL(12,3))")
        db.execute("INSERT INTO moments VALUES (TIMESTAMP '2024-01-31 10:20:30', 1234.5)")
        db.execute("CREATE VIEW shown AS SELECT DATENAME(month, at) AS day, WEEK(at, 3) AS amount, "
                   "DATEPART(week, at) AS week, strftime('%j', at) AS yday, TRUNC(at, 'MM') AS month FROM moments")
        want = db.execute("SELECT day, amount, week, yday, CAST(month AS TEXT) FROM shown")[0]
        check(tuple(want), ("January", 5, 5, "031", "2024-01-01 00:00:00"), "view")
        db.close()
        db = dsadb.connect(live=path)
        check(tuple(db.execute("SELECT day, amount, week, yday, CAST(month AS TEXT) FROM shown")[0]), tuple(want),
              "view reopened")
        db.close()


def main():
    dsadb = load(sys.argv[1])
    sqlite_corpus(dsadb)
    compared = sqlite_random(dsadb)
    cases(dsadb)
    reopened(dsadb)
    print("dialect dates: %d checks passed (%d against this Python's SQLite)" % (CHECKS[0], compared))


if __name__ == "__main__":
    main()
