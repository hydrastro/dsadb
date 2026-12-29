#!/usr/bin/env python3
"""Assertions: CREATE ASSERTION, deferral, SET CONSTRAINTS and DROP ASSERTION.

Random assertions over two tables, immediate, deferrable or initially
deferred, guard random INSERT, UPDATE, DELETE and TRUNCATE statements in
autocommit and in transactions that end in COMMIT or ROLLBACK, with SET
CONSTRAINTS switching modes. SQLite runs the same statements; after each
one the assertions that are immediate at that point are evaluated there,
and a false one means the statement must fail and leave nothing (a
savepoint undoes it in SQLite). At COMMIT, and when an autocommit
statement ends, the deferred ones decide: a false one must fail the
COMMIT and roll the transaction back. SET CONSTRAINTS ... IMMEDIATE checks
what becomes immediate. Contents must match throughout. Fixed cases cover
errors, triggers that repair a row before the statement ends, the
information schema, DROP and RENAME of tables an assertion names, and
assertions surviving the log and a checkpoint."""
import ctypes as C
import os
import random
import shutil
import sqlite3
import sys
import tempfile

from windows import Engine

CONDITIONS = [
    "NOT EXISTS (SELECT 1 FROM a WHERE x < %d)",
    "(SELECT COUNT(*) FROM a) <= %d",
    "COALESCE((SELECT SUM(x) FROM a), 0) <= COALESCE((SELECT SUM(y) FROM b), 0) + %d",
    "NOT EXISTS (SELECT 1 FROM a WHERE x > %d AND NOT EXISTS (SELECT 1 FROM b WHERE b.y = a.x))",
    "(SELECT COUNT(*) FROM b WHERE y IS NULL) < %d",
    "NOT EXISTS (SELECT x FROM a WHERE x IS NOT NULL GROUP BY x HAVING COUNT(*) > %d)",
]
MODES = ["", " NOT DEFERRABLE", " DEFERRABLE", " DEFERRABLE INITIALLY IMMEDIATE", " DEFERRABLE INITIALLY DEFERRED"]


class Assertion:
    def __init__(self, name, condition, mode):
        self.name, self.condition, self.mode = name, condition, mode
        self.deferrable = "DEFERRABLE" in mode and "NOT" not in mode
        self.initially = "INITIALLY DEFERRED" in mode


class Runner:
    def __init__(self, library, rng):
        self.rng = rng
        self.e = Engine(library)
        self.lite = sqlite3.connect(":memory:", isolation_level=None)
        self.assertions = []
        self.transaction = False
        self.deferred = {}            # SET CONSTRAINTS overrides in this transaction
        self.next_id = 1
        self.stats = {"ok": 0, "refused": 0, "commits": 0, "failed_commits": 0, "set": 0}

    def both(self, sql):
        got = self.e.run(sql)
        assert not (isinstance(got, tuple) and got[0] == "error" and got[1] not in (-8,)), (sql, got)
        return got

    def is_deferred(self, a):
        if not a.deferrable:
            return False
        return self.deferred.get(a.name, a.initially)

    def holds(self, a):
        value = self.lite.execute("SELECT (%s)" % a.condition).fetchone()[0]
        return value is None or bool(value)

    def violated(self, deferred):
        return [a for a in self.assertions if self.is_deferred(a) == deferred and not self.holds(a)]

    def compare(self):
        for t in ("a", "b"):
            sql = "SELECT * FROM %s ORDER BY id" % t
            mine = self.e.run(sql)
            theirs = [tuple(r) for r in self.lite.execute(sql)]
            assert mine == theirs, (t, mine, theirs)

    def change(self):
        rng = self.rng
        table = rng.choice(["a", "b"])
        col = "x" if table == "a" else "y"
        kind = rng.random()
        if kind < 0.5:
            rows = []
            for _ in range(rng.randint(1, 3)):
                v = "NULL" if rng.random() < 0.1 else str(rng.randint(-2, 9))
                rows.append("(%d, %s)" % (self.next_id, v))
                self.next_id += 1
            sql = "INSERT INTO %s VALUES %s" % (table, ", ".join(rows))
        elif kind < 0.8:
            sql = "UPDATE %s SET %s = %s WHERE id %% %d = %d" % (
                table, col, rng.choice(["%s + 1" % col, "%s - 3" % col, str(rng.randint(-1, 8)), "NULL"]),
                rng.randint(2, 4), rng.randint(0, 1))
        elif kind < 0.97:
            sql = "DELETE FROM %s WHERE id %% %d = %d" % (table, rng.randint(2, 5), rng.randint(0, 2))
        else:
            sql = "TRUNCATE %s" % table
        if not self.transaction:
            self.lite.execute("BEGIN")
        self.lite.execute("SAVEPOINT s")
        self.lite.execute(sql.replace("TRUNCATE", "DELETE FROM"))
        bad = self.violated(False)
        if not self.transaction and not bad:
            bad = self.violated(True)
        got = self.both(sql)
        if bad:
            assert isinstance(got, tuple) and "assertion" in got[2], (sql, got, [a.name for a in bad])
            self.lite.execute("ROLLBACK TO s")
            self.stats["refused"] += 1
        else:
            assert got == [], (sql, got)
            self.stats["ok"] += 1
        self.lite.execute("RELEASE s")
        if not self.transaction:
            self.lite.execute("COMMIT")

    def end(self):
        if self.rng.random() < 0.3:
            assert self.both("ROLLBACK") == []
            self.lite.execute("ROLLBACK")
        else:
            bad = self.violated(True) + self.violated(False)
            got = self.both("COMMIT")
            if bad:
                assert isinstance(got, tuple) and "assertion" in got[2], got
                self.lite.execute("ROLLBACK")
                self.stats["failed_commits"] += 1
            else:
                assert got == [], got
                self.lite.execute("COMMIT")
                self.stats["commits"] += 1
        self.transaction = False
        self.deferred = {}

    def set_constraints(self):
        rng = self.rng
        deferrable = [a for a in self.assertions if a.deferrable]
        names = rng.sample(deferrable, rng.randint(1, len(deferrable))) if deferrable and rng.random() < 0.7 else None
        mode = rng.choice(["DEFERRED", "IMMEDIATE"])
        sql = "SET CONSTRAINTS %s %s" % (", ".join(a.name for a in names) if names else "ALL", mode)
        scope = names if names else deferrable
        got = self.both(sql)
        if mode == "IMMEDIATE":
            bad = [a for a in scope if self.is_deferred(a) and not self.holds(a)]
            if bad:
                assert isinstance(got, tuple) and "assertion" in got[2], (sql, got)
                return
        assert got == [], (sql, got)
        for a in scope:
            self.deferred[a.name] = mode == "DEFERRED"
        self.stats["set"] += 1

    def run(self, steps):
        for t, col in (("a", "x"), ("b", "y")):
            ddl = "CREATE TABLE %s (id INTEGER PRIMARY KEY, %s INTEGER)" % (t, col)
            assert self.e.run(ddl) == []
            self.lite.execute(ddl)
        for i in range(self.rng.randint(1, 3)):
            template = self.rng.choice(CONDITIONS)
            a = Assertion("as%d" % i, template % self.rng.randint(0, 4), self.rng.choice(MODES))
            got = self.e.run("CREATE ASSERTION %s CHECK (%s)%s" % (a.name, a.condition, a.mode))
            if got == []:
                self.assertions.append(a)
            else:
                assert not self.holds(a) and "violated" in got[2], got
        for _ in range(steps):
            roll = self.rng.random()
            if not self.transaction and roll < 0.15:
                assert self.both("BEGIN") == []
                self.lite.execute("BEGIN")
                self.transaction = True
            elif self.transaction and roll < 0.22:
                self.end()
            elif self.transaction and roll < 0.28:
                self.set_constraints()
            else:
                self.change()
            self.compare()
        if self.transaction:
            self.end()
        self.compare()


def random_rounds(library):
    totals = {}
    for seed in range(40):
        runner = Runner(library, random.Random(52100 + seed))
        runner.run(120)
        for k, v in runner.stats.items():
            totals[k] = totals.get(k, 0) + v
    return totals


def expect(e, sql, expected):
    got = e.run(sql)
    if isinstance(expected, str):
        assert isinstance(got, tuple) and expected in got[2], (sql, got)
    elif isinstance(expected, int):
        assert isinstance(got, tuple) and got[1] == expected, (sql, got)
    else:
        assert got == expected, (sql, got, expected)


def fixed(library):
    e = Engine(library)
    cases = [
        ("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)", []),
        ("CREATE TABLE log (n INTEGER)", []),
        ("INSERT INTO t VALUES (1, 5)", []),
        ("CREATE ASSERTION pos CHECK (NOT EXISTS (SELECT 1 FROM t WHERE v < 0))", []),
        ("CREATE ASSERTION pos CHECK (TRUE)", "assertion already exists"),
        ("CREATE ASSERTION t CHECK (TRUE)", "table already exists"),
        ("CREATE ASSERTION no CHECK ((SELECT COUNT(*) FROM t) = 0)", "assertion no violated"),
        ("CREATE ASSERTION nb CHECK (1 + 1)", "must be BOOLEAN"),
        ("CREATE ASSERTION np CHECK (? > 1)", "cannot contain parameters"),
        ("CREATE ASSERTION nt CHECK (EXISTS (SELECT 1 FROM nothing))", -7),
        ("CREATE ASSERTION nd CHECK (TRUE) NOT DEFERRABLE INITIALLY DEFERRED", -4),
        ("CREATE ASSERTION nu CHECK (NULL)", []),
        ("CREATE ASSERTION sp CHECK (  TRUE   )", []),
        ("SELECT check_clause FROM information_schema.check_constraints WHERE constraint_name = 'sp'", [("TRUE",)]),
        ("DROP ASSERTION sp", []),
        ("INSERT INTO t VALUES (2, -1)", "assertion pos violated"),
        ("INSERT INTO t VALUES (2, 1), (3, -1)", "assertion pos violated"),
        ("SELECT COUNT(*) FROM t", [(1,)]),
        # Checked when the outermost statement ends: a trigger may repair.
        ("CREATE TRIGGER fix AFTER INSERT ON t FOR EACH ROW UPDATE t SET v = ABS(v) WHERE id = new.id", []),
        ("INSERT INTO t VALUES (2, -7)", []),
        ("SELECT v FROM t WHERE id = 2", [(7,)]),
        ("DROP TRIGGER fix", []),
        ("CREATE TRIGGER two AFTER DELETE ON t FOR EACH ROW BEGIN ATOMIC "
         "INSERT INTO t VALUES (old.id + 100, -1); UPDATE t SET v = 1 WHERE id = old.id + 100; END", []),
        ("DELETE FROM t WHERE id = 2", []),
        ("SELECT id, v FROM t ORDER BY id", [(1, 5), (102, 1)]),
        ("DROP TRIGGER two", []),
        ("DELETE FROM t WHERE id = 102", []),
        ("INSERT INTO t VALUES (2, 7)", []),
        ("CREATE TRIGGER bad AFTER UPDATE ON t FOR EACH ROW INSERT INTO t VALUES (new.id + 100, -1)", []),
        ("UPDATE t SET v = v + 1 WHERE id = 1", "assertion pos violated"),
        ("DROP TRIGGER bad", []),
        ("MERGE INTO t USING (SELECT 1 AS id) AS s ON t.id = s.id WHEN MATCHED THEN UPDATE SET v = -3",
         "assertion pos violated"),
        ("CREATE VIEW tv AS SELECT id, v FROM t", []),
        ("INSERT INTO tv VALUES (9, -9)", "assertion pos violated"),
        # Deferred: checked at COMMIT, or when made immediate.
        ("CREATE ASSERTION few CHECK ((SELECT COUNT(*) FROM t) <= 3) DEFERRABLE INITIALLY DEFERRED", []),
        ("BEGIN", []),
        ("INSERT INTO t VALUES (10, 1), (11, 1)", []),
        ("SET CONSTRAINTS few IMMEDIATE", "assertion few violated"),
        ("SET CONSTRAINTS pos DEFERRED", 'constraint "pos" is not deferrable'),
        ("SET CONSTRAINTS nothing DEFERRED", -7),
        ("DELETE FROM t WHERE id = 11", []),
        ("SET CONSTRAINTS ALL IMMEDIATE", []),
        ("INSERT INTO t VALUES (12, 1)", "assertion few violated"),
        ("SET CONSTRAINTS few DEFERRED", []),
        ("INSERT INTO t VALUES (12, 1)", []),
        ("COMMIT", "assertion few violated"),
        ("SELECT COUNT(*) FROM t", [(2,)]),
        ("INSERT INTO t VALUES (13, 1), (14, 1)", "assertion few violated"),
        ("SELECT constraint_name, is_deferrable, initially_deferred FROM information_schema.assertions "
         "ORDER BY 1", [("few", "YES", "YES"), ("nu", "NO", "NO"), ("pos", "NO", "NO")]),
        ("SELECT check_clause FROM information_schema.check_constraints WHERE constraint_name = 'pos'",
         [("NOT EXISTS (SELECT 1 FROM t WHERE v < 0)",)]),
        ("SELECT COUNT(*) FROM information_schema.tables WHERE table_name IN ('pos', 'few')", [(0,)]),
        ("SELECT COUNT(*) FROM information_schema.views WHERE table_name IN ('pos', 'few')", [(0,)]),
        ("SELECT * FROM pos", "an assertion is not a table"),
        ("INSERT INTO pos VALUES (TRUE)", "an assertion is not a table"),
        ("CREATE TRIGGER tr AFTER INSERT ON pos FOR EACH ROW INSERT INTO log VALUES (1)", -5),
        ("CREATE TRIGGER tr INSTEAD OF INSERT ON pos FOR EACH ROW INSERT INTO log VALUES (1)", -5),
        ("ALTER TABLE pos RENAME TO p2", "an assertion is not a table"),
        ("TRUNCATE pos", "an assertion is not a table"),
        ("ALTER TABLE pos ADD COLUMN z INTEGER", "an assertion is not a table"),
        ("DROP TABLE pos", "an assertion; use DROP ASSERTION"),
        ("DROP VIEW pos", "an assertion; use DROP ASSERTION"),
        ("DROP ASSERTION t", "not an assertion"),
        ("DROP TABLE t", "t is used by assertion"),
        ("ALTER TABLE t RENAME TO t2", "t is used by assertion"),
        ("DROP TABLE log", []),
        # A condition must stay BOOLEAN when what it reads is replaced.
        ("CREATE TABLE cfg (on_ BOOLEAN)", []),
        ("INSERT INTO cfg VALUES (TRUE)", []),
        ("CREATE VIEW flag AS SELECT on_ FROM cfg", []),
        ("CREATE ASSERTION enabled CHECK ((SELECT on_ FROM flag))", []),
        ("CREATE OR REPLACE VIEW flag AS SELECT 1 AS on_ FROM cfg", []),
        ("UPDATE cfg SET on_ = FALSE", "must be BOOLEAN"),
        ("DROP ASSERTION enabled", []),
        ("CREATE FUNCTION total() RETURNS INTEGER READS SQL DATA RETURN (SELECT COUNT(*) FROM cfg)", []),
        ("CREATE ASSERTION one CHECK (total() <= 1)", []),
        ("INSERT INTO cfg VALUES (TRUE)", "assertion one violated"),
        ("DROP ASSERTION one", []),
        ("DROP FUNCTION total", []),
        # Only assertions that read a changed table are evaluated.
        ("CREATE SEQUENCE probe", []),
        ("CREATE ASSERTION counted CHECK (NEXTVAL('probe') > 0)", []),
        ("INSERT INTO cfg VALUES (FALSE)", []),
        ("SELECT NEXTVAL('probe')", [(2,)]),
        ("DROP ASSERTION counted", []),
        ("DROP SEQUENCE probe", []),
        # SET CONSTRAINTS ... IMMEDIATE checks only what it names.
        ("CREATE ASSERTION d1 CHECK ((SELECT COUNT(*) FROM cfg) < 5) DEFERRABLE INITIALLY DEFERRED", []),
        ("CREATE ASSERTION d2 CHECK ((SELECT COUNT(*) FROM cfg) < 3) DEFERRABLE INITIALLY DEFERRED", []),
        ("BEGIN", []),
        ("INSERT INTO cfg VALUES (TRUE), (TRUE)", []),
        ("SET CONSTRAINTS d1 IMMEDIATE", []),
        ("SET CONSTRAINTS d2 IMMEDIATE", "assertion d2 violated"),
        ("ROLLBACK", []),
        ("DROP ASSERTION d1", []),
        ("DROP ASSERTION d2", []),
        ("DROP VIEW flag", []),
        ("DROP TABLE cfg", []),
        ("DROP ASSERTION pos", []),
        ("DROP ASSERTION few", []),
        ("DROP ASSERTION IF EXISTS pos", []),
        ("INSERT INTO t VALUES (20, -20)", []),
        ("DROP ASSERTION nu", []),
        ("DROP VIEW tv", []),
        ("DROP TABLE t", []),
    ]
    for sql, expected in cases:
        expect(e, sql, expected)
    return len(cases)


def live(library):
    """Assertions survive the log, a checkpoint and reopening."""
    e = Engine(library)
    lib = e.lib
    lib.db_open_live.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_live.restype = C.c_int
    assert lib.db_close(e.db) == 0
    path = tempfile.mkdtemp(prefix="dsadb-assertions-")
    try:
        def reopen():
            if e.db:
                assert lib.db_close(e.db) == 0
            e.db = C.c_void_p()
            assert lib.db_open_live(None, path.encode(), C.byref(e.db)) == 0
        e.db = None
        reopen()
        for sql in ["CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)",
                    "CREATE ASSERTION small CHECK ((SELECT COALESCE(MAX(v), 0) FROM t) < 10) "
                    "DEFERRABLE INITIALLY DEFERRED",
                    "INSERT INTO t VALUES (1, 1)"]:
            assert e.run(sql) == [], sql
        reopen()
        expect(e, "INSERT INTO t VALUES (2, 50)", "assertion small violated")
        assert e.run("CHECKPOINT") == []
        reopen()
        expect(e, "UPDATE t SET v = 10", "assertion small violated")
        expect(e, "SELECT * FROM information_schema.assertions",
               [("dsadb", "public", "small", "YES", "YES")])
        assert e.run("DROP ASSERTION small") == []
        reopen()
        expect(e, "UPDATE t SET v = 10", [])
        assert lib.db_close(e.db) == 0
    finally:
        shutil.rmtree(path)


def corrupt(library):
    """A stored assertion must have its form."""
    import zlib
    e = Engine(library)
    lib = e.lib
    lib.db_save_snapshot.argtypes = [C.c_void_p, C.c_char_p]
    lib.db_save_snapshot.restype = C.c_int
    lib.db_open_snapshot.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_snapshot.restype = C.c_int
    assert e.run("CREATE TABLE t (v INTEGER)") == []
    assert e.run("CREATE ASSERTION pos CHECK (NOT EXISTS (SELECT 1 FROM t WHERE v < 0))") == []
    path = tempfile.mktemp(prefix="dsadb-assertion-", suffix=".snap")
    try:
        assert lib.db_save_snapshot(e.db, path.encode()) == 0
        image = bytearray(open(path, "rb").read())
        for old, new in [(b"v < 0))", b"v < 0)x"), (b"ASSERTION NOT", b"ASSERTION NOR")]:
            at = image.find(old)
            assert at >= 0, old
            bad = bytearray(image)
            bad[at:at + len(old)] = new
            for page in range(0, len(bad), 4096):
                crc = zlib.crc32(bytes(bad[page:page + 4092])) & 0xFFFFFFFF
                bad[page + 4092:page + 4096] = crc.to_bytes(4, "little")
            open(path, "wb").write(bytes(bad))
            db = C.c_void_p()
            assert lib.db_open_snapshot(None, path.encode(), C.byref(db)) == -13, new
    finally:
        os.remove(path)


def main(library):
    totals = random_rounds(library)
    count = fixed(library)
    live(library)
    corrupt(library)
    print("assertion checks passed: %d changes kept, %d refused, %d commits, %d refused commits, "
          "%d SET CONSTRAINTS; %d fixed cases" % (totals["ok"], totals["refused"], totals["commits"],
                                                  totals["failed_commits"], totals["set"], count))


if __name__ == "__main__":
    main(os.path.abspath(sys.argv[1]))
