#!/usr/bin/env python3
"""SQLSTATE: every failure reports a five-character code (SQL:2023 24.1).

Each case runs on a fresh connection after its setup and must fail with
the expected status and SQLSTATE; the CLI prints the code after the
status name.

Usage: sqlstate.py DSADB_MODULE.so DSADB_CLI
"""
import importlib.util
import subprocess
import sys


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


SETUP = [
    "CREATE TABLE p (id INTEGER PRIMARY KEY, v INTEGER NOT NULL, s VARCHAR(3), CHECK (v >= 0))",
    "CREATE TABLE c (id INTEGER PRIMARY KEY, p INTEGER REFERENCES p)",
    "CREATE TABLE u (a INTEGER, b INTEGER, UNIQUE (a))",
    "CREATE TABLE w (k INTEGER, f DATE, t DATE, PERIOD FOR span (f, t), PRIMARY KEY (k, span WITHOUT OVERLAPS))",
    "CREATE VIEW pv AS SELECT id, v FROM p WHERE v < 10 WITH CHECK OPTION",
    "CREATE SEQUENCE sq MAXVALUE 2",
    "INSERT INTO p VALUES (1, 1, 'a'), (2, 2, 'b')",
    "INSERT INTO c VALUES (1, 1)",
    "INSERT INTO u VALUES (1, 1)",
    "INSERT INTO w VALUES (1, DATE '2024-01-01', DATE '2024-02-01')",
]

CASES = [
    # (sql, status, sqlstate)
    ("SELECT 1/0", "RANGE", "22012"),
    ("SELECT 7 % 0", "RANGE", "22012"),
    ("SELECT 2147483647 + 1", "RANGE", "22003"),
    ("SELECT CAST('abc' AS INTEGER)", "TYPE", "22018"),
    ("SELECT CAST('x' AS BOOLEAN)", "RANGE", "22018"),
    ("SELECT CAST('abc' AS DOUBLE PRECISION)", "TYPE", "22018"),
    ("SELECT CAST('2024-02-30' AS DATE)", "RANGE", "22007"),
    ("SELECT DATE '9999-12-31' + 1", "RANGE", "22008"),
    ("SELECT INTERVAL '1' YEAR * 9999999999", "RANGE", "22015"),
    ("SELECT CAST('1 day' AS INTERVAL YEAR)", "TYPE", "22006"),
    ("SELECT LN(0)", "RANGE", "2201E"),
    ("SELECT POWER(0, -1)", "RANGE", "2201F"),
    ("SELECT SQRT(-1)", "RANGE", "2201F"),
    ("SELECT WIDTH_BUCKET(1, 0, 10, 0)", "RANGE", "2201G"),
    ("SELECT NTILE(0) OVER () FROM p", "RANGE", "22014"),
    ("SELECT NTH_VALUE(v, 0) OVER () FROM p", "RANGE", "22016"),
    ("SELECT SUM(v) OVER (ORDER BY id ROWS BETWEEN -1 PRECEDING AND CURRENT ROW) FROM p", "RANGE", "22013"),
    ("SELECT 'a' LIKE 'a' ESCAPE 'xy'", "RANGE", "22019"),
    ("SELECT 'a' LIKE 'a!' ESCAPE '!'", "RANGE", "22025"),
    ("SELECT SUBSTRING('abc' FROM 1 FOR -1)", "RANGE", "22011"),
    ("SELECT SUBSTRING('abc' SIMILAR 'a#\"b' ESCAPE '#')", "RANGE", "2200C"),
    ("SELECT TRIM('ab' FROM 'abc')", "RANGE", "22027"),
    ("SELECT * FROM p TABLESAMPLE BERNOULLI (150)", "RANGE", "2202H"),
    ("SELECT * FROM p FETCH FIRST -1 ROWS ONLY", "RANGE", "2201W"),
    ("SELECT NEXT VALUE FOR sq, NEXT VALUE FOR sq FROM p, p AS q", "RANGE", "2200H"),
    ("SELECT (SELECT v FROM p)", "CONSTRAINT", "21000"),
    ("INSERT INTO p VALUES (1, 5, 'x')", "CONSTRAINT", "23505"),
    ("INSERT INTO u VALUES (1, 9)", "CONSTRAINT", "23505"),
    ("INSERT INTO p (id, s) VALUES (9, 'x')", "CONSTRAINT", "23502"),
    ("INSERT INTO p VALUES (9, NULL, 'x')", "CONSTRAINT", "23502"),
    ("INSERT INTO p VALUES (9, -1, 'x')", "CONSTRAINT", "23514"),
    ("INSERT INTO c VALUES (9, 77)", "CONSTRAINT", "23503"),
    ("DELETE FROM p WHERE id = 1", "CONSTRAINT", "23503"),
    ("INSERT INTO w VALUES (1, DATE '2024-01-15', DATE '2024-03-01')", "CONSTRAINT", "23P01"),
    ("INSERT INTO w VALUES (2, DATE '2024-03-01', DATE '2024-01-01')", "CONSTRAINT", "23514"),
    ("INSERT INTO pv VALUES (5, 50)", "CONSTRAINT", "44000"),
    ("INSERT INTO p VALUES (9, 1, 'long')", "CONSTRAINT", "22001"),
    ("MERGE INTO p USING (VALUES (1), (1)) AS s (k) ON p.id = s.k WHEN MATCHED THEN UPDATE SET v = 3",
     "CONSTRAINT", "21000"),
    ("SELECT nope FROM p", "NOT_FOUND", "42703"),
    ("SELECT * FROM nope", "NOT_FOUND", "42P01"),
    ("SELECT NEXT VALUE FOR nope", "NOT_FOUND", "42P01"),
    ("SELECT nope(1)", "SYNTAX", "42883"),
    ("SELEC 1", "SYNTAX", "42601"),
    ("SELECT (1", "SYNTAX", "42601"),
    ("SELECT CAST('a' AS VARCHAR(1)) + 1", "TYPE", "42804"),
    # A quoted string beside a number is read as one, as PostgreSQL does.
    ("SELECT 'a' + 1", "TYPE", "22P02"),
    ("SELECT v, COUNT(*) FROM p GROUP BY s", "TYPE", "42803"),
    ("SELECT * FROM p WHERE SUM(v) > 1", "TYPE", "42803"),
    ("SELECT * FROM p ORDER BY 9", "RANGE", "42P10"),
    ("CREATE TABLE p (x INTEGER)", "CONSTRAINT", "42P07"),
    ("CREATE TABLE z (x INTEGER, x INTEGER)", "CONSTRAINT", "42701"),
    ("ALTER TABLE p ADD COLUMN v INTEGER", "CONSTRAINT", "42701"),
    ("DROP TABLE p RESTRICT", "CONSTRAINT", "2BP01"),
    ("COMMIT", "STATE", "25P01"),
    ("ROLLBACK TO SAVEPOINT nope", "STATE", "25P01"),
    ("SELECT 'a' SIMILAR TO '(a'", None, "2201B"),
    ("SELECT CURRVAL('sq')", "STATE", "55000"),
    ("SELECT 'a' LIKE_REGEX '('", "SYNTAX", "2201B"),
    # DB2's RAISE_ERROR: its own code where it is evaluated, none elsewhere.
    ("SELECT RAISE_ERROR('70001', 'custom')", "CONSTRAINT", "70001"),
    ("SELECT id, CASE WHEN v > 1 THEN RAISE_ERROR('7Z00A', 'big v') ELSE v END FROM p", "CONSTRAINT", "7Z00A"),
    ("UPDATE p SET v = CASE WHEN id = 2 THEN RAISE_ERROR('G1001', 'two') ELSE v END", "CONSTRAINT", "G1001"),
    ("SELECT RAISE_ERROR('00000', 'success class')", "RANGE", "428B3"),
    ("SELECT RAISE_ERROR('7000a', 'lower case')", "RANGE", "428B3"),
    ("SELECT RAISE_ERROR(NULL, 'no code')", "RANGE", "428B3"),
    ("SELECT RAISE_ERROR(1, 'x')", "TYPE", None),
]


def check(dsadb, cases):
    count = 0
    for sql, status, state in cases:
        db = dsadb.connect()
        for statement in SETUP:
            db.execute(statement)
        try:
            db.execute(sql)
        except dsadb.Error as e:
            assert isinstance(e.sqlstate, str) and len(e.sqlstate) == 5, (sql, e.sqlstate)
            assert status is None or e.status == status, (sql, e.status, status, str(e))
            assert state is None or e.sqlstate == state, (sql, e.sqlstate, state, str(e))
            count += 1
            continue
        assert status is None and state is None, ("no error", sql)
    return count


def triggers(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)")
    db.execute("CREATE TRIGGER guard BEFORE INSERT ON t REFERENCING NEW ROW AS n FOR EACH ROW "
               "WHEN (n.v < 0) SIGNAL SQLSTATE '45001' SET MESSAGE_TEXT = 'negative'")
    db.execute("INSERT INTO t VALUES (1, 1)")
    try:
        db.execute("INSERT INTO t VALUES (2, -1)")
    except dsadb.Error as e:
        assert e.sqlstate == "45001" and "negative" in str(e), (e.sqlstate, str(e))
    else:
        raise AssertionError("SIGNAL did not fail")
    # Success leaves no state behind.
    assert db.execute("SELECT COUNT(*) FROM t") == [(1,)]
    assert db.execute("SELECT id, CASE WHEN id > 5 THEN RAISE_ERROR('70001', 'x') ELSE TRUE END FROM t") == \
        [(1, True)]
    db.execute("BEGIN")
    for sql, state in (("ROLLBACK TO SAVEPOINT nope", "3B001"), ("BEGIN", "25001")):
        try:
            db.execute(sql)
        except dsadb.Error as e:
            assert e.sqlstate == state, (sql, e.sqlstate, str(e))
        else:
            raise AssertionError(sql)
    db.execute("ROLLBACK")
    # Failures the module finds itself.
    for call, state in ((lambda: db.execute("SELECT ?"), "07001"), (lambda: db.execute("SELECT ?", (1, 2)), "07001")):
        try:
            call()
        except dsadb.Error as e:
            assert e.sqlstate == state and e.status == "STATE", (e.sqlstate, str(e))
    db.close()
    try:
        db.execute("SELECT 1")
    except dsadb.Error as e:
        assert e.sqlstate == "08003", e.sqlstate
    try:
        dsadb.connect(load="/nonexistent/snapshot")
    except dsadb.Error as e:
        assert e.status == "NOT_FOUND" and e.sqlstate == "42704", (e.status, e.sqlstate)
    return 2


def cli(path):
    out = subprocess.run([path, "-e", "SELECT 1/0"], capture_output=True, text=True)
    assert out.returncode == 1 and "RANGE 22012 at byte 8: division by zero" in out.stderr, out.stderr
    out = subprocess.run([path, "-e", "CREATE TABLE t (id INTEGER PRIMARY KEY); INSERT INTO t VALUES (1), (1)"],
                         capture_output=True, text=True)
    assert "CONSTRAINT 23505" in out.stderr, out.stderr
    return 2


def main():
    dsadb = load(sys.argv[1])
    total = check(dsadb, CASES) + triggers(dsadb) + cli(sys.argv[2])
    print("SQLSTATE checks passed: %d" % total)


if __name__ == "__main__":
    main()
