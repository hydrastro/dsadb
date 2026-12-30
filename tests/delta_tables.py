#!/usr/bin/env python3
"""Data change delta tables: SELECT ... FROM {OLD | NEW | FINAL} TABLE
(INSERT | UPDATE | DELETE | MERGE ...) AS name.

Random data changes run inside random queries on the engine. On sqlite3 the
same change runs with RETURNING inside a savepoint: the delta table is built
from its rows (OLD TABLE from the rows as they were before the change), the
query runs over it, and the savepoint is rolled back where the statement
must fail, because the change, FINAL TABLE's check or the query fails. Both
engines must then return the same rows and hold the same rows. The table
has AFTER triggers that change rows they fire for and a foreign key to
itself with ON UPDATE CASCADE and ON DELETE SET NULL, so FINAL TABLE
sometimes must fail. MERGE, which sqlite3 lacks, is checked against the
engine's rows before and after it. Fixed cases cover the placement rules,
prepared statements, atomicity in and out of transactions, views,
persistence and memory limits."""
import collections
import ctypes as C
import random
import shutil
import sqlite3
import sys
import tempfile

from windows import Batch, Engine

SCHEMA = [
    "CREATE TABLE t (k INTEGER PRIMARY KEY, code INTEGER UNIQUE, a INTEGER CHECK (a BETWEEN -50 AND 50), "
    "b TEXT, parent INTEGER REFERENCES t (code) ON UPDATE CASCADE ON DELETE SET NULL)",
    "CREATE TABLE log (k INTEGER)",
    "CREATE TABLE u (k INTEGER PRIMARY KEY, v INTEGER)",
]
# (engine, sqlite3): an AFTER trigger that changes the row it fires for,
# one that changes a row of another table only, and one that changes an
# inserted row.
TRIGGERS = [
    ("CREATE TRIGGER tr_upd AFTER UPDATE OF a ON t FOR EACH ROW WHEN (new.a = 7 AND (new.b IS NULL OR "
     "new.b <> 'trig')) UPDATE t SET b = 'trig' WHERE k = new.k",
     "CREATE TRIGGER tr_upd AFTER UPDATE OF a ON t FOR EACH ROW WHEN new.a = 7 AND (new.b IS NULL OR "
     "new.b <> 'trig') BEGIN UPDATE t SET b = 'trig' WHERE k = new.k; END"),
    ("CREATE TRIGGER tr_log AFTER INSERT ON t FOR EACH ROW WHEN (new.a = 8) INSERT INTO log VALUES (new.k)",
     "CREATE TRIGGER tr_log AFTER INSERT ON t FOR EACH ROW WHEN new.a = 8 BEGIN INSERT INTO log VALUES (new.k); "
     "END"),
    ("CREATE TRIGGER tr_ins AFTER INSERT ON t FOR EACH ROW WHEN (new.a = 9) UPDATE t SET a = 10 WHERE k = new.k",
     "CREATE TRIGGER tr_ins AFTER INSERT ON t FOR EACH ROW WHEN new.a = 9 BEGIN UPDATE t SET a = 10 "
     "WHERE k = new.k; END"),
]
WORDS = ["ab", "cd", "ef", "trig", None]
FINAL_CHANGED = "a trigger or referential action changed a row of FINAL TABLE"
COLUMNS = ("k", "code", "a", "b", "parent")


def normal(rows):
    return collections.Counter(tuple(int(v) if hasattr(v, "as_tuple") else v for v in row) for row in rows)


def lit(v):
    return "NULL" if v is None else "'%s'" % v if isinstance(v, str) else str(v)


def expect(e, sql, expected):
    got = e.run(sql)
    if isinstance(expected, str):
        assert isinstance(got, tuple) and expected in got[2], (sql, got)
    elif isinstance(expected, int):
        assert isinstance(got, tuple) and got[1] == expected, (sql, got)
    else:
        assert got == expected, (sql, got, expected)


class Runner:
    def __init__(self, library, rng):
        self.e = Engine(library)
        self.lite = sqlite3.connect(":memory:", isolation_level=None)
        self.lite.execute("PRAGMA foreign_keys = ON")
        self.rng = rng
        self.stats = collections.Counter()
        for sql in SCHEMA:
            assert self.e.run(sql) == [], sql
            self.lite.execute(sql)
        for mine, theirs in TRIGGERS:
            assert self.e.run(mine) == [], mine
            self.lite.execute(theirs)

    def rows(self, table="t"):
        mine = self.e.run("SELECT * FROM %s" % table)
        theirs = self.lite.execute("SELECT * FROM %s" % table).fetchall()
        assert normal(mine) == normal(theirs), (table, sorted(mine, key=str), sorted(theirs, key=str))
        return {row[0]: row for row in theirs} if table == "t" else None

    def codes(self):
        return [r[0] for r in self.lite.execute("SELECT code FROM t WHERE code IS NOT NULL").fetchall()]

    def keys(self):
        return [r[0] for r in self.lite.execute("SELECT k FROM t").fetchall()]

    def parent(self):
        rng = self.rng
        codes = self.codes()
        roll = rng.random()
        if roll < 0.4 or not codes:
            return None
        return rng.choice(codes) if roll < 0.95 else 999

    def value(self):
        rng = self.rng
        roll = rng.random()
        if roll < 0.08:
            return None
        if roll < 0.12:
            return rng.choice([60, -60])
        if roll < 0.3:
            return rng.choice([7, 8, 9])
        return rng.randint(-10, 12)

    # The data change: (kind, sql, delta kinds allowed).
    def change(self):
        rng = self.rng
        keys = self.keys() or [1]
        roll = rng.random()
        if roll < 0.3:
            rows = []
            for _ in range(rng.randint(1, 3)):
                k = rng.choice(keys) if rng.random() < 0.1 else rng.randint(1, 400)
                code = rng.choice(self.codes() or [1]) if rng.random() < 0.05 else rng.randint(1, 10 ** 6)
                rows.append("(%d, %d, %s, %s, %s)" % (k, code, lit(self.value()), lit(rng.choice(WORDS)),
                                                      lit(self.parent())))
            return "INSERT", "INSERT INTO t (k, code, a, b, parent) VALUES " + ", ".join(rows)
        if roll < 0.38:
            return "INSERT", ("INSERT INTO t (k, code, a, b, parent) SELECT k + %d, k * 1000 + %d, v, 's', NULL "
                              "FROM u WHERE v > %d" % (rng.randint(400, 900), rng.randint(0, 999),
                                                       rng.randint(-10, 10)))
        if roll < 0.5:
            k = rng.choice(keys) if rng.random() < 0.7 else rng.randint(1, 400)
            assign = rng.choice(["a = excluded.a", "a = excluded.a, b = 'up'", "b = excluded.b",
                                 "a = t.a + 1"])
            return "UPSERT", ("INSERT INTO t (k, code, a, b, parent) VALUES (%d, %d, %s, %s, NULL) "
                              "ON CONFLICT (k) DO UPDATE SET %s" % (k, rng.randint(1, 10 ** 6),
                                                                    lit(self.value()), lit(rng.choice(WORDS)),
                                                                    assign))
        if roll < 0.62:
            return "UPDATE", "UPDATE t SET a = %s, b = %s WHERE a > %d" % (
                rng.choice(["a + 1", "a - 2", "7", "%d" % rng.randint(-10, 10), "60"]),
                rng.choice(["b", "'u'", "NULL"]), rng.randint(-10, 10))
        if roll < 0.72:
            # Only one row's code changes, so no row of the statement sees
            # another's referential action.
            code = rng.choice(self.codes() or [1]) if rng.random() < 0.1 else rng.randint(1, 10 ** 6)
            return "UPDATE", "UPDATE t SET code = %d WHERE k = %d" % (code, rng.choice(keys))
        if roll < 0.78:
            return "UPDATE", "UPDATE t SET parent = %s WHERE k = %d" % (lit(self.parent()), rng.choice(keys))
        if roll < 0.9:
            return "DELETE", "DELETE FROM t WHERE a < %d" % rng.randint(-12, 2)
        return "DELETE", "DELETE FROM t WHERE k = %d" % rng.choice(keys)

    def query(self, delta):
        rng = self.rng
        n = rng.randint(-10, 12)
        shapes = [
            ("SELECT * FROM %s AS x" % delta, None),
            ("SELECT x.k, x.a * 2 FROM %s AS x WHERE x.a > %d" % (delta, n), None),
            ("SELECT COUNT(*), SUM(x.a), MIN(x.b) FROM %s AS x" % delta, None),
            ("SELECT x.k, 100 / (x.a - %d) FROM %s AS x" % (n, delta), n),
            ("SELECT x.k, y.k FROM %s AS x JOIN t AS y ON y.parent = x.code" % delta, None),
            ("SELECT x.k, (SELECT COUNT(*) FROM t) FROM %s AS x" % delta, None),
            ("SELECT x.b, COUNT(*) FROM %s AS x GROUP BY x.b" % delta, None),
        ]
        return rng.choice(shapes)

    def round(self):
        rng = self.rng
        before = self.rows()
        self.rows("log")
        if rng.random() < 0.15:
            self.merge(before)
            return
        if rng.random() < 0.1:
            self.refill_u()
        kind, sql = self.change()
        choices = {"INSERT": ["NEW", "FINAL"], "UPSERT": ["NEW", "FINAL"],
                   "UPDATE": ["OLD", "NEW", "FINAL"], "DELETE": ["OLD"]}[kind]
        which = rng.choice(choices)
        text, divisor = self.query("%s TABLE (%s)" % (which, sql))
        got = self.e.run(text)
        lite = self.lite
        lite.execute("SAVEPOINT s")
        try:
            returned = lite.execute(sql + " RETURNING *").fetchall()
        except sqlite3.IntegrityError:
            lite.execute("ROLLBACK TO s")
            lite.execute("RELEASE s")
            assert isinstance(got, tuple) and got[1] == -8, (text, got)
            self.stats["refused"] += 1
            return
        delta = [before[r[0]] for r in returned] if which == "OLD" else returned
        failure = None
        if which == "FINAL":
            for r in returned:
                now = lite.execute("SELECT * FROM t WHERE k = ?", (r[0],)).fetchall()
                if now != [r]:
                    failure = FINAL_CHANGED
        if failure is None and divisor is not None and any(r[2] == divisor for r in delta):
            failure = "division by zero"
        if failure:
            lite.execute("ROLLBACK TO s")
            lite.execute("RELEASE s")
            assert isinstance(got, tuple) and failure in got[2], (text, got, failure)
            self.stats["final" if failure == FINAL_CHANGED else "query failed"] += 1
            return
        lite.execute("CREATE TEMP TABLE xd (k, code, a, b, parent)")
        lite.executemany("INSERT INTO xd VALUES (?, ?, ?, ?, ?)", delta)
        expected = lite.execute(text.replace("%s TABLE (%s)" % (which, sql), "xd")).fetchall()
        lite.execute("DROP TABLE xd")
        lite.execute("RELEASE s")
        assert not isinstance(got, tuple), (text, got)
        assert normal(got) == normal(expected), (text, got, expected)
        self.stats[which] += 1

    def refill_u(self):
        rng = self.rng
        rows = ["(%d, %d)" % (k, rng.randint(-10, 10)) for k in rng.sample(range(1, 400), rng.randint(0, 6))]
        for target in (self.e.run, self.lite.execute):
            target("DELETE FROM u")
            if rows:
                target("INSERT INTO u VALUES " + ", ".join(rows))

    def merge(self, before):
        """MERGE on the engine alone, checked against its rows before and
        after; sqlite3 then copies the engine's rows."""
        rng = self.rng
        self.refill_u()
        source = dict(self.lite.execute("SELECT k, v FROM u").fetchall())
        cut = rng.randint(-10, 10)
        salt = rng.randint(0, 9)
        codes = self.codes()
        fixed_code = rng.choice(codes) if codes and rng.random() < 0.2 else None
        a = rng.choice([9, rng.randint(-5, 5), rng.randint(-5, 5)])
        which = rng.choice(["OLD", "NEW", "FINAL"])
        sql = ("MERGE INTO t USING u ON t.k = u.k WHEN MATCHED AND u.v < %d THEN DELETE "
               "WHEN MATCHED THEN UPDATE SET b = COALESCE(t.b, '') || '+' "
               "WHEN NOT MATCHED THEN INSERT (k, code, a, b, parent) VALUES (u.k, %s, %d, 'm', NULL)"
               % (cut, "u.k * 10 + %d" % salt if fixed_code is None else fixed_code, a))
        got = self.e.run("SELECT * FROM %s TABLE (%s) AS x" % (which, sql))
        after = {row[0]: row for row in self.e.run("SELECT * FROM t")}
        matched = [k for k in source if k in before]
        deleted = [k for k in matched if source[k] < cut]
        updated = [k for k in matched if source[k] >= cut]
        inserted = [k for k in source if k not in before]
        new_codes = [k * 10 + salt if fixed_code is None else fixed_code for k in inserted]
        if which == "OLD":
            expected = [before[k] for k in matched]
        else:
            expected = [before[k][:3] + ((before[k][3] or "") + "+",) + before[k][4:] for k in updated]
            expected += [(k, code, a, "m", None) for k, code in zip(inserted, new_codes)]
        # The codes after the change must stay unique; FINAL TABLE fails
        # where an insert fires tr_ins or a delete sets an updated row's
        # parent to NULL.
        kept = [before[k][1] for k in before if k not in deleted] + new_codes
        duplicate = len(set(kept)) < len(kept)
        gone = set(before[k][1] for k in deleted)
        final = which == "FINAL" and ((inserted and a == 9) or any(before[k][4] in gone for k in updated))
        if isinstance(got, tuple):
            assert after == before, (got, sql)
            assert (duplicate and got[1] == -8) or (not duplicate and final and FINAL_CHANGED in got[2]), \
                (got, sql)
            self.stats["merge refused"] += 1
            return
        assert not duplicate and not final, (sql, which, got)
        assert normal(got) == normal(expected), (sql, which, got, expected)
        if which == "FINAL":
            assert all(after[r[0]] == r for r in expected), (sql, got)
        self.lite.execute("PRAGMA foreign_keys = OFF")
        for name in ("tr_upd", "tr_log", "tr_ins"):
            self.lite.execute("DROP TRIGGER " + name)
        self.lite.execute("DELETE FROM t")
        self.lite.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?)", list(after.values()))
        for _, theirs in TRIGGERS:
            self.lite.execute(theirs)
        self.lite.execute("PRAGMA foreign_keys = ON")
        self.stats["merge"] += 1


def random_rounds(library, seed, rounds):
    runner = Runner(library, random.Random(seed))
    for _ in range(rounds):
        runner.round()
    runner.rows()
    runner.rows("log")
    return runner.stats


def fetch(e, s):
    rows = []
    batch = C.POINTER(Batch)()
    while True:
        status = e.lib.db_next(s, C.byref(batch))
        if status == 2:
            return rows
        if status != 1:
            return ("error", status, e.error()[1])
        b = batch.contents
        for r in range(b.row_count):
            rows.append(tuple(b.columns[c].integers[r] if b.columns[c].valid[r] else None
                              for c in range(b.column_count)))


def fixed(library):
    e = Engine(library)
    count = 0

    def case(sql, expected):
        nonlocal count
        expect(e, sql, expected)
        count += 1

    for sql in ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER CHECK (a < 100), b TEXT DEFAULT 'd')",
                "CREATE TABLE other (n INTEGER)", "INSERT INTO other VALUES (1), (2)"]:
        case(sql, [])
    # The rows each kind returns.
    case("SELECT * FROM FINAL TABLE (INSERT INTO t (id, a) VALUES (1, 10), (2, 20)) AS x",
         [(1, 10, "d"), (2, 20, "d")])
    case("SELECT * FROM NEW TABLE (UPDATE t SET a = a + 1 WHERE id = 1) AS x", [(1, 11, "d")])
    case("SELECT * FROM OLD TABLE (UPDATE t SET a = a + 1 WHERE id = 1) AS x", [(1, 11, "d")])
    case("SELECT * FROM t", [(1, 12, "d"), (2, 20, "d")])
    case("SELECT id FROM OLD TABLE (DELETE FROM t WHERE id = 2) AS x", [(2,)])
    case("SELECT * FROM NEW TABLE (INSERT INTO t DEFAULT VALUES) AS x", [(3, None, "d")])
    case("SELECT x.i, x.bb FROM FINAL TABLE (INSERT INTO t VALUES (4, 1, 'q')) AS x (i, aa, bb)", [(4, "q")])
    case("SELECT * FROM NEW TABLE (UPDATE t SET a = 0 WHERE id < 0) AS x", [])
    case("SELECT COUNT(*) FROM OLD TABLE (DELETE FROM t WHERE id > 2) AS x", [(2,)])
    case("SELECT * FROM FINAL TABLE (INSERT INTO t (id, a) VALUES (1, 5) ON CONFLICT (id) DO UPDATE "
         "SET a = excluded.a + t.a) AS x", [(1, 17, "d")])
    case("SELECT * FROM NEW TABLE (INSERT INTO t (id, a) VALUES (1, 5) ON CONFLICT DO NOTHING) AS x", [])
    # Every other FROM item reads the tables as the change left them.
    case("SELECT x.id, o.n, (SELECT COUNT(*) FROM t) FROM FINAL TABLE (INSERT INTO t (id) VALUES (5)) AS x "
         "CROSS JOIN other AS o", [(5, 1, 2), (5, 2, 2)])
    case("SELECT y.id FROM t AS y, OLD TABLE (DELETE FROM t WHERE id = 5) AS x", [(1,)])
    case("SELECT * FROM FINAL TABLE (INSERT INTO t (id) VALUES (6)) AS x, "
         "OLD TABLE (DELETE FROM t WHERE id = 6) AS y", [(6, None, "d", 6, None, "d")])
    case("SELECT * FROM t", [(1, 17, "d")])
    # The kinds and the statements they take.
    case("SELECT * FROM OLD TABLE (INSERT INTO t (id) VALUES (9)) AS x", "OLD TABLE needs UPDATE or DELETE")
    case("SELECT * FROM NEW TABLE (DELETE FROM t) AS x", "NEW and FINAL TABLE need INSERT or UPDATE")
    case("SELECT * FROM FINAL TABLE (DELETE FROM t) AS x", "NEW and FINAL TABLE need INSERT or UPDATE")
    case("SELECT * FROM FINAL TABLE (SELECT 1) AS x", "expected INSERT, UPDATE, DELETE or MERGE")
    case("SELECT * FROM FINAL TABLE (TRUNCATE t) AS x", "expected INSERT, UPDATE, DELETE or MERGE")
    case("SELECT * FROM FINAL TABLE (INSERT INTO t (id) VALUES (9) RETURNING id) AS x", -4)
    # Without a correlation name the rows are named by the changed table.
    case("SELECT t.id, b FROM FINAL TABLE (INSERT INTO t (id) VALUES (9))", [(9, "d")])
    case("SELECT id FROM OLD TABLE (DELETE FROM t WHERE id = 9)", [(9,)])
    case("SELECT * FROM FINAL TABLE INSERT INTO t (id) VALUES (9) AS x", -4)
    # Only in the FROM clause of the outermost query.
    for sql in ["SELECT * FROM (SELECT * FROM FINAL TABLE (INSERT INTO t (id) VALUES (9)) AS x) AS y",
                "SELECT * FROM t WHERE id IN (SELECT id FROM OLD TABLE (DELETE FROM t) AS d)",
                "SELECT (SELECT COUNT(*) FROM OLD TABLE (DELETE FROM t) AS d)",
                "WITH c AS (SELECT * FROM OLD TABLE (DELETE FROM t) AS d) SELECT * FROM c",
                "SELECT * FROM t UNION ALL SELECT * FROM FINAL TABLE (INSERT INTO t (id) VALUES (9)) AS x",
                "INSERT INTO other SELECT a FROM OLD TABLE (DELETE FROM t) AS d",
                "UPDATE other SET n = (SELECT COUNT(*) FROM OLD TABLE (DELETE FROM t) AS d)",
                "CREATE VIEW v AS SELECT * FROM FINAL TABLE (INSERT INTO t (id) VALUES (9)) AS x",
                "CREATE TABLE c AS SELECT * FROM OLD TABLE (DELETE FROM t) AS d",
                "SELECT * FROM t, LATERAL (SELECT * FROM OLD TABLE (DELETE FROM other) AS d) AS l",
                "MERGE INTO other USING OLD TABLE (DELETE FROM t) AS d ON other.n = d.a "
                "WHEN MATCHED THEN DELETE"]:
        case(sql, "a delta table must be in the FROM clause of the outermost query")
    case("CREATE FUNCTION f() RETURNS INTEGER RETURN (SELECT COUNT(*) FROM OLD TABLE (DELETE FROM t) AS d)",
         "a function cannot modify SQL data")
    case("CREATE TRIGGER tr AFTER INSERT ON other FOR EACH ROW SELECT * FROM OLD TABLE (DELETE FROM t) AS d",
         "a trigger runs INSERT, UPDATE, DELETE, MERGE, CALL, SET or SIGNAL")
    case("SELECT * FROM t", [(1, 17, "d")])
    case("SELECT * FROM final table AS x", -4)
    case("CREATE TABLE new (n INTEGER)", [])
    case("INSERT INTO new VALUES (1)", [])
    case("SELECT * FROM new, new AS old", [(1, 1)])
    case("DROP TABLE new", [])
    eights = ", ".join([" + ".join(["(SELECT 1)"] * 8)] * 7)
    case("SELECT %s, %s, x.id FROM FINAL TABLE (INSERT INTO t (id) VALUES (9)) AS x" %
         (eights, " + ".join(["(SELECT 1)"] * 7)), [(8,) * 7 + (7, 9)])
    case("SELECT %s, %s, x.id FROM FINAL TABLE (INSERT INTO t (id) VALUES (10)) AS x" %
         (eights, " + ".join(["(SELECT 1)"] * 8)), "too many nested queries")
    case("DELETE FROM t WHERE id = 9", [])
    # The change reads the query's clock.
    case("CREATE TABLE stamps (id INTEGER PRIMARY KEY, at TIMESTAMP DEFAULT CURRENT_TIMESTAMP, d DATE)", [])
    case("SELECT x.at > TIMESTAMP '2020-01-01 00:00:00', x.d > DATE '2020-01-01', x.at = CURRENT_TIMESTAMP "
         "FROM FINAL TABLE (INSERT INTO stamps (id, d) VALUES (1, CURRENT_DATE)) AS x", [(True, True, True)])
    case("SELECT x.d > DATE '2020-01-01' FROM NEW TABLE (UPDATE stamps SET d = CURRENT_DATE - 1) AS x", [(True,)])
    case("CREATE VIEW stamp_view AS SELECT id, d FROM stamps", [])
    case("SELECT * FROM FINAL TABLE (INSERT INTO stamp_view VALUES (2, NULL) ON CONFLICT DO NOTHING) AS x",
         "ON CONFLICT is not supported through a view")
    case("INSERT INTO stamp_view VALUES (2, NULL) ON CONFLICT DO NOTHING", "ON CONFLICT is not supported through a view")
    # One statement: the change is undone when the query fails, or when its
    # constraints or FINAL TABLE's check do.
    case("SELECT 1 / (x.id - 7) FROM FINAL TABLE (INSERT INTO t (id) VALUES (7)) AS x", "division by zero")
    case("SELECT * FROM FINAL TABLE (INSERT INTO t (id, a) VALUES (7, 1), (8, 100)) AS x", -8)
    case("SELECT * FROM FINAL TABLE (INSERT INTO t (id) VALUES (7)) AS x, "
         "FINAL TABLE (INSERT INTO t (id) VALUES (7)) AS y", "duplicate key value violates unique constraint")
    case("SELECT * FROM t", [(1, 17, "d")])
    case("BEGIN", [])
    case("INSERT INTO t (id) VALUES (20)", [])
    case("SAVEPOINT p", [])
    case("SELECT x.id / 0 FROM NEW TABLE (UPDATE t SET a = 1) AS x", "division by zero")
    case("SELECT * FROM FINAL TABLE (INSERT INTO t (id) VALUES (21)) AS x", [(21, None, "d")])
    case("ROLLBACK TO p", [])
    case("SELECT * FROM t", [(1, 17, "d"), (20, None, "d")])
    case("COMMIT", [])
    case("BEGIN READ ONLY", [])
    case("SELECT * FROM FINAL TABLE (INSERT INTO t (id) VALUES (30)) AS x", "READ ONLY")
    case("COMMIT", [])
    case("DELETE FROM t WHERE id = 20", [])
    # FINAL TABLE: AFTER triggers and referential actions may change other
    # rows, but not the rows it returns.
    case("CREATE TABLE seen (n INTEGER)", [])
    case("CREATE TRIGGER log_it AFTER INSERT ON t FOR EACH ROW INSERT INTO seen VALUES (new.id)", [])
    case("CREATE TRIGGER fix_it AFTER INSERT ON t FOR EACH ROW WHEN (new.b = 'fix') "
         "UPDATE t SET a = 99 WHERE id = new.id", [])
    case("CREATE TRIGGER fix_other AFTER INSERT ON t FOR EACH ROW WHEN (new.b = 'other') "
         "UPDATE t SET a = 98 WHERE id = 1", [])
    case("SELECT * FROM FINAL TABLE (INSERT INTO t (id, b) VALUES (40, 'ok'), (41, 'other')) AS x",
         [(40, None, "ok"), (41, None, "other")])
    case("SELECT * FROM FINAL TABLE (INSERT INTO t (id, b) VALUES (42, 'ok'), (43, 'fix')) AS x", FINAL_CHANGED)
    case("SELECT * FROM NEW TABLE (INSERT INTO t (id, b) VALUES (42, 'ok'), (43, 'fix')) AS x",
         [(42, None, "ok"), (43, None, "fix")])
    case("SELECT * FROM t WHERE id > 1", [(40, None, "ok"), (41, None, "other"), (42, None, "ok"),
                                          (43, 99, "fix")])
    case("SELECT * FROM seen", [(40,), (41,), (42,), (43,)])
    case("CREATE TRIGGER drop_it AFTER UPDATE ON t FOR EACH ROW WHEN (new.b = 'gone') DELETE FROM t "
         "WHERE id = new.id", [])
    case("SELECT * FROM FINAL TABLE (UPDATE t SET b = 'gone' WHERE id = 42) AS x", FINAL_CHANGED)
    case("SELECT * FROM OLD TABLE (UPDATE t SET b = 'gone' WHERE id = 42) AS x", [(42, None, "ok")])
    case("SELECT COUNT(*) FROM t WHERE id = 42", [(0,)])
    case("CREATE TABLE lone (id INTEGER PRIMARY KEY, b TEXT)", [])
    case("CREATE TRIGGER lone_gone AFTER UPDATE ON lone FOR EACH ROW DELETE FROM lone WHERE id = new.id", [])
    case("INSERT INTO lone VALUES (1, 'x')", [])
    case("SELECT * FROM FINAL TABLE (UPDATE lone SET b = 'y') AS x", FINAL_CHANGED)
    case("SELECT * FROM lone", [(1, "x")])
    case("CREATE TABLE tree (id INTEGER PRIMARY KEY, up INTEGER REFERENCES tree (id) ON UPDATE CASCADE)", [])
    case("INSERT INTO tree VALUES (1, NULL), (2, 1), (3, 3)", [])
    case("SELECT * FROM FINAL TABLE (UPDATE tree SET id = 10 WHERE id = 1) AS x", [(10, None)])
    case("SELECT * FROM FINAL TABLE (UPDATE tree SET id = 30 WHERE id = 3) AS x", FINAL_CHANGED)
    case("SELECT * FROM tree ORDER BY id", [(2, 10), (3, 3), (10, None)])
    # MERGE: inserted and updated rows are new, updated and deleted ones old.
    case("CREATE TABLE m (k INTEGER PRIMARY KEY, v TEXT)", [])
    case("INSERT INTO m VALUES (1, 'a'), (2, 'b'), (3, 'c')", [])
    merge = ("MERGE INTO m USING (SELECT 1 AS k UNION ALL SELECT 2 UNION ALL SELECT 4) AS s ON m.k = s.k "
             "WHEN MATCHED AND s.k = 1 THEN DELETE WHEN MATCHED THEN UPDATE SET v = 'u' "
             "WHEN NOT MATCHED THEN INSERT VALUES (s.k, 'i')")
    case("SELECT * FROM OLD TABLE (%s) AS x ORDER BY k" % merge, [(1, "a"), (2, "b")])
    case("SELECT * FROM m ORDER BY k", [(2, "u"), (3, "c"), (4, "i")])
    case("INSERT INTO m VALUES (1, 'a')", [])
    case("DELETE FROM m WHERE k = 4", [])
    case("SELECT * FROM FINAL TABLE (%s) AS x ORDER BY k" % merge, [(2, "u"), (4, "i")])
    case("SELECT * FROM NEW TABLE (MERGE INTO m USING (SELECT 9 AS k) AS s ON m.k = s.k "
         "WHEN MATCHED THEN DELETE) AS x", [])
    # A plain view's rows are the view's columns; a view changed through
    # INSTEAD OF triggers has no rows to return.
    case("CREATE VIEW low AS SELECT id, a FROM t WHERE a IS NULL OR a < 50", [])
    case("SELECT * FROM FINAL TABLE (INSERT INTO low VALUES (60, 1)) AS x", [(60, 1)])
    case("SELECT * FROM OLD TABLE (UPDATE low SET a = 2 WHERE id = 60) AS x", [(60, 1)])
    case("SELECT * FROM OLD TABLE (DELETE FROM low WHERE id = 60) AS x", [(60, 2)])
    case("CREATE VIEW names AS SELECT id FROM t", [])
    case("CREATE TRIGGER names_in INSTEAD OF INSERT ON names FOR EACH ROW INSERT INTO t (id) VALUES (new.id)", [])
    case("SELECT * FROM FINAL TABLE (INSERT INTO names VALUES (61)) AS x",
         "a delta table cannot change a view through INSTEAD OF triggers")
    case("EXPLAIN SELECT * FROM FINAL TABLE (INSERT INTO t (id) VALUES (62)) AS x",
         [("SCAN TABLE | DATA CHANGE x [INSERT VALUES | CHECK | FINAL TABLE]",)])
    case("EXPLAIN SELECT * FROM OLD TABLE (MERGE INTO m USING other ON m.k = other.n WHEN MATCHED THEN DELETE) "
         "AS x", [("SCAN TABLE | DATA CHANGE x [MERGE | OLD TABLE]",)])
    for sql, plan in [("OLD TABLE (UPDATE t SET a = 1)", "UPDATE"), ("NEW TABLE (UPDATE t SET a = 1)", "UPDATE"),
                      ("OLD TABLE (DELETE FROM t)", "DELETE")]:
        got = e.run("EXPLAIN SELECT * FROM %s AS x" % sql)
        assert got[0][0].startswith("SCAN TABLE | DATA CHANGE x [") and \
            got[0][0].endswith(" | %s]" % sql.split(" (")[0]), (sql, got)
        count += 1
    case("EXPLAIN SELECT * FROM NEW TABLE (MERGE INTO m USING other ON m.k = other.n WHEN MATCHED THEN DELETE) "
         "AS x", [("SCAN TABLE | DATA CHANGE x [MERGE | NEW TABLE]",)])
    case("EXPLAIN SELECT * FROM FINAL TABLE (MERGE INTO m USING other ON m.k = other.n WHEN MATCHED THEN DELETE) "
         "AS x", [("SCAN TABLE | DATA CHANGE x [MERGE | FINAL TABLE]",)])
    case("EXPLAIN SELECT * FROM (SELECT 1 AS one) AS x", [("SCAN TABLE | MATERIALIZE x [CONSTANT ROW]",)])
    case("SELECT COUNT(*) FROM t WHERE id = 62", [(0,)])
    return count


def prepared(library):
    """Parameters of the change and of the query; each execution changes
    again; cursors and later DDL."""
    e = Engine(library)
    lib = e.lib
    lib.db_bind_integer.argtypes = [C.c_void_p, C.c_size_t, C.c_long]
    lib.db_bind_integer.restype = C.c_int
    lib.db_reset.argtypes = [C.c_void_p]
    lib.db_reset.restype = None
    assert e.run("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER)") == []
    s = C.c_void_p()
    sql = b"SELECT x.id, x.a + ? FROM FINAL TABLE (INSERT INTO t VALUES (?, ?)) AS x WHERE x.a > ?"
    assert lib.db_prepare(e.db, sql, C.byref(s)) == 0

    def run(values):
        for n, v in enumerate(values):
            assert lib.db_bind_integer(s, n + 1, v) == 0, e.error()
        status = lib.db_execute(s)
        result = fetch(e, s) if status == 0 else ("error", status, e.error()[1])
        lib.db_reset(s)
        return result

    assert run([100, 1, 10, 5]) == [(1, 110)]
    assert run([100, 2, 3, 5]) == []
    assert run([100, 1, 1, 0])[1] == -8
    assert e.run("SELECT * FROM t") == [(1, 10), (2, 3)]
    # A buffered result outlives later changes and can be reset half read.
    assert lib.db_bind_integer(s, 2, 3) == 0 and lib.db_bind_integer(s, 3, 30) == 0
    assert lib.db_execute(s) == 0
    assert e.run("DELETE FROM t") == []
    assert fetch(e, s) == [(3, 130)]
    lib.db_reset(s)
    # An open cursor blocks the change, as it blocks other writes.
    reader = C.c_void_p()
    assert lib.db_prepare(e.db, b"SELECT * FROM t", C.byref(reader)) == 0
    assert e.run("INSERT INTO t VALUES (5, 5)") == []
    assert lib.db_execute(reader) == 0
    batch = C.POINTER(Batch)()
    assert lib.db_next(reader, C.byref(batch)) == 1
    assert run([0, 6, 6, 0])[1] == -9
    lib.db_reset(reader)
    assert run([0, 6, 6, 0]) == [(6, 6)]
    lib.db_finalize(reader)
    # A changed or dropped table is prepared again.
    assert e.run("ALTER TABLE t ADD COLUMN c INTEGER") == []
    assert run([0, 7, 7, 0])[1] == -10
    lib.db_finalize(s)
    assert lib.db_prepare(e.db, b"SELECT * FROM OLD TABLE (DELETE FROM t WHERE id = ?) AS x", C.byref(s)) == 0
    assert e.run("DROP TABLE t") == []
    assert e.run("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER)") == []
    assert run([5])[1] == -10
    lib.db_finalize(s)
    return 9


def live(library):
    """Changes made by a query are logged, survive a checkpoint and
    reopening, and a failed query leaves nothing behind."""
    e = Engine(library)
    lib = e.lib
    lib.db_open_live.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_live.restype = C.c_int
    assert lib.db_close(e.db) == 0
    e.db = None
    path = tempfile.mkdtemp(prefix="dsadb-delta-")
    try:
        def reopen():
            if e.db:
                assert lib.db_close(e.db) == 0
            e.db = C.c_void_p()
            assert lib.db_open_live(None, path.encode(), C.byref(e.db)) == 0
        reopen()
        assert e.run("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER)") == []
        assert e.run("SELECT * FROM FINAL TABLE (INSERT INTO t VALUES (1, 1), (2, 2)) AS x") == [(1, 1), (2, 2)]
        expect(e, "SELECT 1 / 0 FROM FINAL TABLE (INSERT INTO t VALUES (3, 3)) AS x", "division by zero")
        reopen()
        assert e.run("SELECT * FROM t") == [(1, 1), (2, 2)]
        assert e.run("SELECT * FROM OLD TABLE (UPDATE t SET a = 10 WHERE id = 1) AS x") == [(1, 1)]
        assert e.run("CHECKPOINT") == []
        assert e.run("SELECT * FROM OLD TABLE (DELETE FROM t WHERE id = 2) AS x") == [(2, 2)]
        reopen()
        assert e.run("SELECT * FROM t") == [(1, 10)]
        assert lib.db_close(e.db) == 0
    finally:
        shutil.rmtree(path)
    return 6


class Config(C.Structure):
    _fields_ = [("memory_limit", C.c_size_t), ("max_sql_bytes", C.c_size_t),
                ("max_expression_nodes", C.c_size_t), ("max_expression_depth", C.c_size_t),
                ("batch_rows", C.c_size_t), ("allocate", C.c_void_p), ("release", C.c_void_p),
                ("allocator_user", C.c_void_p)]


def limits(library):
    """A result too large for the memory limit fails, and so does its
    change; an assertion the change breaks does too."""
    e = Engine(library)
    lib = e.lib
    lib.db_config_init.argtypes = [C.POINTER(Config)]
    lib.db_open.argtypes = [C.POINTER(Config), C.POINTER(C.c_void_p)]
    config = Config()
    lib.db_config_init(C.byref(config))
    config.memory_limit = 4 * 1024 * 1024
    assert lib.db_close(e.db) == 0
    e.db = C.c_void_p()
    assert lib.db_open(C.byref(config), C.byref(e.db)) == 0
    assert e.run("CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT)") == []
    assert e.run("INSERT INTO t SELECT x, 'v' FROM generate_series(1, 2000) AS g(x)") == []
    expect(e, "SELECT x.id, REPEAT(x.a, 2000) FROM NEW TABLE (UPDATE t SET a = 'w') AS x", "memory budget exceeded")
    assert e.run("SELECT COUNT(*) FROM t WHERE a = 'v'") == [(2000,)]
    assert e.run("SELECT x.id, REPEAT(x.a, 200) FROM NEW TABLE (UPDATE t SET a = 'w' WHERE id = 1) AS x") == \
        [(1, "w" * 200)]
    assert e.run("CREATE ASSERTION few CHECK ((SELECT COUNT(*) FROM t) < 2001)") == []
    expect(e, "SELECT * FROM FINAL TABLE (INSERT INTO t VALUES (3000, 'x')) AS x", "assertion few violated")
    assert e.run("SELECT * FROM OLD TABLE (DELETE FROM t WHERE id > 1999) AS x") == [(2000, "v")]
    assert e.run("SELECT COUNT(*) FROM t") == [(1999,)]
    return 4


def main():
    library = sys.argv[1] if len(sys.argv) > 1 else "build/libdsadb.so"
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 2000
    totals = collections.Counter()
    for seed in range(4):
        totals.update(random_rounds(library, seed, rounds // 4))
    count = fixed(library) + prepared(library) + live(library) + limits(library)
    print("delta tables: %d OLD, %d NEW, %d FINAL, %d MERGE queries; %d refused changes, %d failed FINAL "
          "checks, %d failed queries, %d refused MERGE; %d fixed cases" %
          (totals["OLD"], totals["NEW"], totals["FINAL"], totals["merge"], totals["refused"], totals["final"],
           totals["query failed"], totals["merge refused"], count))


if __name__ == "__main__":
    main()
