#!/usr/bin/env python3
"""CREATE TABLE ... (LIKE source ...), chained transactions, session values
and DROP ... RESTRICT.

LIKE copies a table's or view's columns with their types, domains and NOT
NULL, and with INCLUDING DEFAULTS, CONSTRAINTS, GENERATED or ALL also its
own defaults, CHECK constraints and generation expressions; the copies
are checked through the information schema and by writing rows. Random
column definitions are copied and compared column by column. COMMIT and
ROLLBACK AND CHAIN start a transaction with the same access mode."""
import random
import sys

from windows import Engine

TYPES = ["INTEGER", "SMALLINT", "BIGINT", "TEXT", "VARCHAR(7)", "CHAR(3)", "DECIMAL(9,3)", "DOUBLE PRECISION",
         "BOOLEAN", "DATE", "TIME(2)", "TIMESTAMP(4)", "INTERVAL DAY TO SECOND(1)", "dom"]
DEFAULTS = {"INTEGER": "3", "SMALLINT": "-4", "BIGINT": "5000000000", "TEXT": "'t'", "VARCHAR(7)": "'v'",
            "CHAR(3)": "'c'", "DECIMAL(9,3)": "1.25", "DOUBLE PRECISION": "2.5e0", "BOOLEAN": "TRUE",
            "DATE": "DATE '2020-01-02'", "TIME(2)": "CURRENT_TIME", "TIMESTAMP(4)": "CURRENT_TIMESTAMP",
            "INTERVAL DAY TO SECOND(1)": "INTERVAL '2' DAY", "dom": "9"}
COLUMNS = ("SELECT column_name, data_type, is_nullable, column_default, character_maximum_length, "
           "numeric_precision, numeric_scale, datetime_precision, domain_name FROM information_schema.columns "
           "WHERE table_name = '%s' ORDER BY ordinal_position")


def expect(e, sql, expected):
    got = e.run(sql)
    if isinstance(expected, str):
        assert isinstance(got, tuple) and expected in got[2], (sql, got)
    elif isinstance(expected, int):
        assert isinstance(got, tuple) and got[1] == expected, (sql, got)
    else:
        assert got == expected, (sql, got, expected)


def random_copies(e, rng):
    assert e.run("CREATE DOMAIN dom AS INTEGER DEFAULT 4 CHECK (VALUE > 0)") == []
    for n in range(60):
        cols = []
        for i in range(rng.randint(1, 6)):
            t = rng.choice(TYPES)
            sql = "c%d %s" % (i, t)
            if rng.random() < 0.5:
                sql += " DEFAULT " + DEFAULTS[t]
            if rng.random() < 0.3:
                sql += " NOT NULL"
            cols.append(sql)
        assert e.run("CREATE TABLE s%d (%s)" % (n, ", ".join(cols))) == [], cols
        option = rng.choice(["", " INCLUDING DEFAULTS", " EXCLUDING DEFAULTS", " INCLUDING ALL"])
        assert e.run("CREATE TABLE d%d (LIKE s%d%s)" % (n, n, option)) == []
        source = e.run(COLUMNS % ("s%d" % n))
        copy = e.run(COLUMNS % ("d%d" % n))
        if "INCLUDING" not in option:
            source = [r[:3] + (None,) + r[4:] for r in source]
        assert source == copy, (option, source, copy)
    return 60


def fixed(e):
    cases = [
        ("CREATE DOMAIN pos AS INTEGER DEFAULT 7 CHECK (VALUE > 0)", []),
        ("CREATE TABLE src (id INTEGER PRIMARY KEY, a TEXT NOT NULL DEFAULT 'x', b DECIMAL(6,2) DEFAULT 1.5, "
         "c pos, d INTEGER GENERATED ALWAYS AS (id * 2) STORED, CONSTRAINT bpos CHECK (b >= 0))", []),
        ("CREATE TABLE c1 (LIKE src)", []),
        ("INSERT INTO c1 (id, a) VALUES (1, 'q')", []),
        ("SELECT * FROM c1", [(1, "q", None, 7, None)]),
        ("INSERT INTO c1 (id, a, b) VALUES (2, 'q', -1)", []),
        ("INSERT INTO c1 (id, a, c) VALUES (3, 'q', -1)", "pos_check"),
        ("INSERT INTO c1 (id) VALUES (4)", -8),
        ("INSERT INTO c1 (id, a) VALUES (1, 'dup')", []),
        ("CREATE TABLE c2 (LIKE src INCLUDING ALL, extra INTEGER)", []),
        ("INSERT INTO c2 (id) VALUES (1)", []),
        ("SELECT * FROM c2", [(1, "x", 1.5, 7, 2, None)]),
        ("INSERT INTO c2 (id, b) VALUES (2, -1)", "CHECK constraint failed: bpos"),
        ("SELECT column_default FROM information_schema.columns WHERE table_name = 'c2' AND column_name = 'c'",
         [(None,)]),
        ("ALTER DOMAIN pos SET DEFAULT 8", []),
        ("INSERT INTO c2 (id) VALUES (3)", []),
        ("SELECT c FROM c2 WHERE id = 3", [(8,)]),
        ("ALTER DOMAIN pos SET DEFAULT 7", []),
        ("CREATE TABLE c3 (pre INTEGER, LIKE src INCLUDING DEFAULTS EXCLUDING CONSTRAINTS)", []),
        ("INSERT INTO c3 (pre, id, b) VALUES (0, 1, -1)", []),
        ("SELECT * FROM c3", [(0, 1, "x", -1, 7, None)]),
        ("CREATE TABLE c4 (LIKE src INCLUDING GENERATED, LIKE c3)", "duplicate column name"),
        ("CREATE TABLE c4 (LIKE src INCLUDING GENERATED)", []),
        ("INSERT INTO c4 (id, a) VALUES (5, 'z')", []),
        ("SELECT d FROM c4", [(10,)]),
        ("CREATE TABLE c5 (x INTEGER, LIKE src INCLUDING GENERATED)", []),
        ("INSERT INTO c5 (x, id, a) VALUES (0, 6, 'z')", []),
        ("SELECT d FROM c5", [(12,)]),
        ("CREATE VIEW v AS SELECT id, a FROM src", []),
        ("CREATE TABLE c6 (LIKE v)", []),
        ("SELECT column_name, data_type, is_nullable FROM information_schema.columns WHERE table_name = 'c6'",
         [("id", "integer", "YES"), ("a", "text", "YES")]),
        ("CREATE TABLE c7 (like INTEGER)", []),
        ("CREATE TABLE c8 (LIKE nothing)", "LIKE needs a table or view"),
        ("CREATE TABLE c8 (LIKE pos)", "LIKE needs a table or view"),
        ("CREATE TABLE c8 (LIKE src INCLUDING NOTHING)", "expected DEFAULTS, CONSTRAINTS, GENERATED or ALL"),
        ("CREATE TABLE c8 (id INTEGER, LIKE src)", "duplicate column name"),
        ("CREATE TABLE big (v INTEGER, %s)" % ", ".join("CHECK (v <> %d)" % i for i in range(64)), []),
        ("CREATE TABLE c8 (CHECK (TRUE), LIKE big INCLUDING CONSTRAINTS)", "too many CHECK constraints"),
        # Chained transactions keep the access mode.
        ("CREATE TABLE t (a INTEGER)", []),
        ("BEGIN", []),
        ("INSERT INTO t VALUES (1)", []),
        ("COMMIT AND CHAIN", []),
        ("INSERT INTO t VALUES (2)", []),
        ("ROLLBACK AND CHAIN", []),
        ("INSERT INTO t VALUES (3)", []),
        ("COMMIT AND NO CHAIN", []),
        ("SELECT * FROM t", [(1,), (3,)]),
        ("COMMIT", "no active transaction"),
        ("START TRANSACTION READ ONLY", []),
        ("COMMIT WORK AND CHAIN", []),
        ("INSERT INTO t VALUES (4)", "READ ONLY"),
        ("ROLLBACK AND CHAIN", []),
        ("INSERT INTO t VALUES (4)", "READ ONLY"),
        ("ROLLBACK", []),
        ("BEGIN", []),
        ("ROLLBACK AND CHAIN", []),
        ("INSERT INTO t VALUES (5)", []),
        ("ROLLBACK", []),
        ("SELECT COUNT(*) FROM t", [(2,)]),
        ("COMMIT AND MAYBE CHAIN", -4),
        # A chained transaction starts with the constraint modes reset.
        ("CREATE ASSERTION few CHECK ((SELECT COUNT(*) FROM t) < 3) DEFERRABLE", []),
        ("BEGIN", []),
        ("SET CONSTRAINTS few DEFERRED", []),
        ("INSERT INTO t VALUES (6)", []),
        ("DELETE FROM t WHERE a = 6", []),
        ("COMMIT AND CHAIN", []),
        ("INSERT INTO t VALUES (6)", "assertion few violated"),
        ("ROLLBACK", []),
        ("DROP ASSERTION few", []),
        # Session values: one user, catalog and schema.
        ("SELECT CURRENT_USER, SESSION_USER, SYSTEM_USER, CURRENT_ROLE, CURRENT_SCHEMA, CURRENT_CATALOG",
         [("dsadb", "dsadb", "dsadb", None, "public", "dsadb")]),
        ("SELECT COUNT(*) FROM information_schema.tables WHERE table_catalog = CURRENT_CATALOG "
         "AND table_schema = CURRENT_SCHEMA AND table_name = 't'", [(1,)]),
        # DROP takes RESTRICT, the only behavior; CASCADE is refused.
        ("DROP TABLE t RESTRICT", []),
        ("DROP VIEW v CASCADE", "CASCADE is not supported"),
        ("DROP VIEW v RESTRICT", []),
        ("DROP TABLE c7 RESTRICT", []),
    ]
    for sql, expected in cases:
        expect(e, sql, expected)
    return len(cases)


def prepared_default(path):
    """LIKE reads the source when prepared and keeps its own copies."""
    import ctypes as C
    e = Engine(path)
    assert e.run("CREATE TABLE s (a TEXT DEFAULT 'first default')") == []
    stmt = C.c_void_p()
    assert e.lib.db_prepare(e.db, b"CREATE TABLE d (LIKE s INCLUDING DEFAULTS)", C.byref(stmt)) == 0
    assert e.run("ALTER TABLE s ALTER COLUMN a SET DEFAULT 'second default'") == []
    assert e.run("ALTER TABLE s ALTER COLUMN a SET DEFAULT 'third default!'") == []
    assert e.lib.db_execute(stmt) == 0
    e.lib.db_finalize(stmt)
    expect(e, "SELECT column_default FROM information_schema.columns WHERE table_name = 'd'",
           [("'first default'",)])


def main(path):
    e = Engine(path)
    count = fixed(e)
    prepared_default(path)
    copies = random_copies(e, random.Random(171))
    print("LIKE, CHAIN and session checks passed: %d random copies, %d fixed cases" % (copies, count))


if __name__ == "__main__":
    main(sys.argv[1])
