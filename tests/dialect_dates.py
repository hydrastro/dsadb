#!/usr/bin/env python3
"""Other databases' date and time functions.

SQLite: date, time, datetime, julianday, unixepoch and strftime with their
modifiers, every query of tests/dates_sqlite.txt (hand-written cases,
seeded random ones under three time zones, then the generator's below
with seed 53) giving SQLite 3.55's answer, everywhere; with a SQLite 3.55
at hand (apsw's or Python's), 1500 more of the generator's queries, of
another seed, are compared with it as well. MySQL: WEEK and YEARWEEK in their eight
modes, INTERVAL n unit (and the compound units), DATE and TIME of a
datetime. Oracle: TRUNC of datetimes by its formats, SYSDATE and
SYSTIMESTAMP. SQL Server: DATEPART and DATENAME, CONVERT with its date
styles both ways, FORMAT with .NET's format strings, and its type names.
Then the same through a table, a view and a reopened database.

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


ORACLE = ["none"]


def sqlite_oracle():
    """SQLite 3.55's date and time functions, which ours follow (the
    corpus's version): apsw's own SQLite when it is that one, else
    Python's when it is. Another version answers some edge cases
    differently (3.53: a second floor, 24:00, years before 1), so with
    neither the random queries are skipped, not compared."""
    try:
        import apsw
        if apsw.sqlite_lib_version().startswith("3.55."):
            connection = apsw.Connection(":memory:")
            return ("apsw's SQLite " + apsw.sqlite_lib_version(),
                    lambda query: connection.execute(query).fetchall()[0][0], apsw.Error)
    except ImportError:
        pass
    try:
        import sqlite3
    except ImportError:
        return None
    if not sqlite3.sqlite_version.startswith("3.55."):
        return None
    connection = sqlite3.connect(":memory:")
    return ("SQLite " + sqlite3.sqlite_version, lambda query: connection.execute(query).fetchone()[0], sqlite3.Error)


def sqlite_random(dsadb, seed=54):
    """Seeded random queries against SQLite 3.55 (sqlite_oracle). Seed
    53's are in the corpus with 3.55's answers, so a live SQLite asks
    another seed's."""
    oracle = sqlite_oracle()
    if not oracle:
        return 0
    ORACLE[0], ask, failure = oracle
    rng = random.Random(seed)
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
            want = ask(query)
        except failure:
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
    # SQLite 3.55's: a second floor takes nothing more back, a year before
    # 1 keeps four digits, 24:00 is the next day's midnight.
    ("date('2024-01-31', '+1 month', 'floor', 'floor')", "2024-02-29"),
    ("date('2023-01-29', '+1 month', 'start of month', 'floor')", "2023-03-01"),
    ("strftime('%Y %G %g', '-0163-07-26')", "-0163 -0163 63"), ("time('24:00')", "00:00:00"),
    ("datetime('2024-12-31 24:00:00')", "2025-01-01 00:00:00"),
    ("datetime('2024-01-01', '+24:00')", "2024-01-02 00:00:00"),
    ("time('24:00:01')", None),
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
    # CONVERT's date styles, to text.
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30.123456', 0)", "Jan 31 2024 10:20AM"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-05 09:05:30.123456', 100)", "Jan  5 2024  9:05AM"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 1)", "01/31/24"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 101)", "01/31/2024"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 2)", "24.01.31"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 102)", "2024.01.31"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 103)", "31/01/2024"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 104)", "31.01.2024"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 105)", "31-01-2024"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 106)", "31 Jan 2024"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 107)", "Jan 31, 2024"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 108)", "10:20:30"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 22:20:30.123456', 109)", "Jan 31 2024 10:20:30:123PM"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 110)", "01-31-2024"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 111)", "2024/01/31"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 112)", "20240131"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30.5', 113)", "31 Jan 2024 10:20:30:500"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30.5', 114)", "10:20:30:500"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30.5', 120)", "2024-01-31 10:20:30"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30.5', 121)", "2024-01-31 10:20:30.500"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30.5', 126)", "2024-01-31T10:20:30.500"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30', 126)", "2024-01-31T10:20:30"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 10:20:30.5', 127)", "2024-01-31T10:20:30.500Z"),
    ("CONVERT(VARCHAR(30), TIMESTAMP '2024-01-31 15:20:30', 22)", "01/31/24  3:20:30 PM"),
    ("CONVERT(VARCHAR(10), TIMESTAMP '2024-01-31 10:20:30', 120)", "2024-01-31"),
    ("CONVERT(VARCHAR(30), DATE '2024-01-31', 100)", "Jan 31 2024"),
    ("CONVERT(VARCHAR(30), TIME '10:20:30', 100)", "10:20AM"),
    ("CONVERT(VARCHAR(40), TIMESTAMPTZ '2024-07-05 21:05:03.25+02', 126)", "2024-07-05T21:05:03.250+02:00"),
    ("CONVERT(VARCHAR(40), TIMESTAMPTZ '2024-07-05 21:05:03.25+02', 127)", "2024-07-05T19:05:03.250Z"),
    # And from text.
    ("CONVERT(DATE, '31/01/2024', 103)", "2024-01-31"),
    ("CONVERT(DATETIME, '01/31/2024 10:20 PM', 101)", "2024-01-31 22:20:00"),
    ("CONVERT(DATETIME, '20240131', 112)", "2024-01-31 00:00:00"),
    ("CONVERT(DATETIME, 'Jan 31 2024 10:20AM', 100)", "2024-01-31 10:20:00"),
    ("CONVERT(DATETIME2, '31 Jan 2024 10:20:30:123', 113)", "2024-01-31 10:20:30.123"),
    ("CONVERT(DATE, '31.01.24', 4)", "2024-01-31"), ("CONVERT(DATE, '31.01.60', 4)", "1960-01-31"),
    ("CONVERT(DATETIME, '2024-01-31T10:20:30Z', 127)", "2024-01-31 10:20:30"),
    ("CONVERT(DATE, 'January 31, 2024', 107)", "2024-01-31"),
    ("CONVERT(DATETIME, '31/13/2024', 103)", "ERR 22007"), ("CONVERT(DATE, 'nonsense', 103)", "ERR 22007"),
    ("CONVERT(VARCHAR(30), DATE '2024-01-31', 50)", "ERR 22007"),
    # CONVERT without a style, and MySQL's CONVERT.
    ("CONVERT(INT, '42')", "42"), ("CONVERT(DECIMAL(10,2), '3.14159')", "3.14"), ("CONVERT(VARCHAR, 42)", "42"),
    ("TRY_CONVERT(INT, 'x')", None), ("CONVERT('42', SIGNED)", "42"), ("CONVERT('2024-01-31', DATE)", "2024-01-31"),
    ("CONVERT('abc' USING utf8mb4)", "abc"), ("CONVERT(3.7, CHAR)", "3.7"), ("CONVERT(3.7, CHAR(1))", "3"),
    # SQL Server's type names.
    ("CAST('2024-01-31 10:20:30.123456' AS DATETIME2)", "2024-01-31 10:20:30.123456"),
    ("CAST('2024-01-31 10:20:30.123456' AS DATETIME2(7))", "2024-01-31 10:20:30.123456"),
    ("CAST('2024-01-31 10:20:30.5' AS SMALLDATETIME)", "2024-01-31 10:20:31"),
    ("CAST(1 AS BIT)", "1"), ("CAST('12.345678' AS MONEY)", "12.3457"), ("CAST('-5' AS SIGNED)", "-5"),
    ("CAST('abc' AS VARCHAR(MAX))", "abc"), ("CAST('abc' AS NVARCHAR(MAX))", "abc"),
    ("CAST('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11' AS UNIQUEIDENTIFIER)", "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11"),
    ("DATEPART(tzoffset, CAST('2007-10-30 12:15:32 +05:10' AS DATETIMEOFFSET(7)))", "310"),
    # FORMAT: datetimes.
    ("FORMAT(TIMESTAMP '2024-01-05 09:05:03.1234', 'yyyy-MM-dd HH:mm:ss.fff')", "2024-01-05 09:05:03.123"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'dddd, MMMM d, yyyy h:mm tt')", "Friday, January 5, 2024 9:05 PM"),
    ("FORMAT(DATE '2024-01-05', 'd')", "1/5/2024"), ("FORMAT(DATE '2024-01-05', 'D')", "Friday, January 5, 2024"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'g')", "1/5/2024 9:05 PM"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'G')", "1/5/2024 9:05:03 PM"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'f')", "Friday, January 5, 2024 9:05 PM"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'F')", "Friday, January 5, 2024 9:05:03 PM"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'M')", "January 5"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'Y')", "January 2024"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03.5', 'o')", "2024-01-05T21:05:03.5000000"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 's')", "2024-01-05T21:05:03"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'u')", "2024-01-05 21:05:03Z"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'R')", "Fri, 05 Jan 2024 21:05:03 GMT"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'MMM dd yy')", "Jan 05 24"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'ss.FFF')", "03"),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'h')", None), ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', '%h')", "9"),
    ("FORMAT(TIMESTAMPTZ '2024-07-05 21:05:03+02', 'yyyy-MM-dd HH:mm zzz K')", "2024-07-05 21:05 +02:00 +02:00"),
    ("FORMAT(TIMESTAMPTZ '2024-07-05 21:05:03+02', 'o')", "2024-07-05T21:05:03.0000000+02:00"),
    ("FORMAT(TIMESTAMPTZ '2024-07-05 21:05:03+02', 'u')", "2024-07-05 19:05:03Z"),
    # Times, as .NET's TimeSpan (the reference's examples first).
    ("FORMAT(TIME '07:35:00', 'hh\\.mm')", "07.35"), ("FORMAT(TIME '07:35:00', 'hh:mm')", None),
    ("FORMAT(TIME '07:35:12.5', 'c')", "07:35:12.5000000"), ("FORMAT(TIME '07:35:12.5', 'g')", "7:35:12.5"),
    ("FORMAT(TIME '07:35:12', 'G')", "0:07:35:12.0000000"),
    # Numbers.
    ("FORMAT(1234567.891, 'N')", "1,234,567.89"), ("FORMAT(1234567.891, 'N0')", "1,234,568"),
    ("FORMAT(-1234.5, 'C')", "($1,234.50)"), ("FORMAT(0.1234, 'P')", "12.34 %"), ("FORMAT(0.1234, 'P1')", "12.3 %"),
    ("FORMAT(42, 'D5')", "00042"), ("FORMAT(-42, 'D')", "-42"), ("FORMAT(255, 'X')", "FF"),
    ("FORMAT(255, 'x4')", "00ff"), ("FORMAT(-1, 'X')", "FFFFFFFF"), ("FORMAT(1.5, 'D')", None),
    ("FORMAT(1234.5678, 'E')", "1.234568E+003"), ("FORMAT(1234.5678, 'e2')", "1.23e+003"),
    ("FORMAT(1234.5678, 'F')", "1234.57"), ("FORMAT(1234.5678, 'F3')", "1234.568"),
    ("FORMAT(1234.5678, 'G')", "1234.5678"), ("FORMAT(CAST(2.675 AS DOUBLE PRECISION), 'F2')", "2.68"),
    ("FORMAT(CAST(1 AS DOUBLE PRECISION) / 3, 'G')", "0.333333333333333"),
    ("FORMAT(123456789, '###-##-####')", "123-45-6789"), ("FORMAT(1234567890, '(###) ###-####')", "(123) 456-7890"),
    ("FORMAT(1234.5, '#,##0.00')", "1,234.50"), ("FORMAT(0.5, '#.##')", ".5"), ("FORMAT(0, '#.##')", ""),
    ("FORMAT(5, '000')", "005"), ("FORMAT(0.256, '0.0%')", "25.6%"), ("FORMAT(-5, '0;(0);zero')", "(5)"),
    ("FORMAT(0, '0;(0);zero')", "zero"), ("FORMAT(1234567, '#,0,')", "1,235"),
    ("FORMAT(12.3, '$#,##0.00')", "$12.30"), ("FORMAT(12, '0.00 ''units''')", "12.00 units"),
    ("FORMAT(NULL, 'N')", None), ("FORMAT(1.5, NULL)", None), ("FORMAT(DATE '2024-01-01', 'Q')", None),
    ("FORMAT(TIMESTAMP '2024-01-05 21:05:03', 'd', 'en-US')", "1/5/2024"),
    ("FORMAT(1.5, 'N', 'de-DE')", "ERR 0A000"),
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
    # Oracle's SYSDATE (whole seconds) and SYSTIMESTAMP, in defaults too.
    row = db.execute("SELECT CAST(SYSDATE AS TEXT), SYSTIMESTAMP IS NOT NULL, SYSDATE() IS NOT NULL")[0]
    check((len(row[0]), row[0][10], row[1], row[2]), (19, " ", True, True), "SYSDATE")
    db.execute("CREATE TABLE stamped (id INTEGER, d DATE DEFAULT SYSDATE, ts TIMESTAMP DEFAULT SYSDATE, "
               "tz TIMESTAMP WITH TIME ZONE DEFAULT SYSTIMESTAMP)")
    db.execute("INSERT INTO stamped (id) VALUES (1)")
    check(db.execute("SELECT d = CURRENT_DATE, ts IS NOT NULL, tz IS NOT NULL, TRUNC(SYSDATE) = CURRENT_DATE "
                     "FROM stamped")[0], (True, True, True, True), "SYSDATE defaults")
    # A column named interval is still a column.
    db.execute("CREATE TABLE spans (interval INTEGER)")
    db.execute("INSERT INTO spans VALUES (5)")
    check(db.execute("SELECT interval + 1 FROM spans")[0][0], 6, "column named interval")
    # CONVERT's styles tell expressions apart.
    db.execute("CREATE TABLE moments (at TIMESTAMP, n DECIMAL(12,3))")
    db.execute("INSERT INTO moments VALUES (TIMESTAMP '2024-01-31 10:20:30', 1234.5), "
               "(TIMESTAMP '2024-02-01 08:00:00', -2), (TIMESTAMP '2024-01-31 23:00:00', 0)")
    rows = db.execute("SELECT CONVERT(VARCHAR(10), at, 103), CONVERT(VARCHAR(10), at, 101), COUNT(*) FROM moments "
                      "GROUP BY CONVERT(VARCHAR(10), at, 103), CONVERT(VARCHAR(10), at, 101) ORDER BY 1")
    check([tuple(r) for r in rows], [("01/02/2024", "02/01/2024", 1), ("31/01/2024", "01/31/2024", 2)], "styles")


def reopened(dsadb):
    """A view's CONVERT and FORMAT through a reopened database."""
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "db")
        db = dsadb.connect(live=path)
        db.execute("CREATE TABLE moments (at TIMESTAMP, n DECIMAL(12,3))")
        db.execute("INSERT INTO moments VALUES (TIMESTAMP '2024-01-31 10:20:30', 1234.5)")
        db.execute("CREATE VIEW shown AS SELECT CONVERT(VARCHAR(10), at, 103) AS day, FORMAT(n, 'N2') AS amount, "
                   "DATEPART(week, at) AS week, strftime('%j', at) AS yday, TRUNC(at, 'MM') AS month FROM moments")
        want = db.execute("SELECT day, amount, week, yday, CAST(month AS TEXT) FROM shown")[0]
        check(tuple(want), ("31/01/2024", "1,234.50", 5, "031", "2024-01-01 00:00:00"), "view")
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
    print("dialect dates: %d checks passed (%d random against %s)" % (CHECKS[0], compared, ORACLE[0]))


if __name__ == "__main__":
    main()
