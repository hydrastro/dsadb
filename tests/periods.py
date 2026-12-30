#!/usr/bin/env python3
"""Application-time periods (SQL:2011): PERIOD FOR, period predicates and
WITHOUT OVERLAPS keys.

Random period predicates (OVERLAPS, EQUALS, CONTAINS a period or a point,
[IMMEDIATELY] PRECEDES and SUCCEEDS) between rows of two temporal tables
and PERIOD (start, end) values, NULL bounds included, are compared with a
Python model of half-open periods. Random INSERT, UPDATE and DELETE
statements on a table with PRIMARY KEY (k, p WITHOUT OVERLAPS) and
UNIQUE (n, p WITHOUT OVERLAPS) keys are compared with a model that applies
each statement and refuses it, wholly, when a period would not start
before it ends or two periods of one key would overlap. Fixed cases cover
the definitions, the information schema, column DDL, correlated and
lateral references, persistence and stored images that break the rules."""
import collections
import ctypes as C
import datetime
import os
import random
import shutil
import sys
import tempfile
import zlib

from windows import Engine

BASE = datetime.date(2020, 1, 1)
RELATIONS = ["OVERLAPS", "EQUALS", "CONTAINS", "PRECEDES", "SUCCEEDS", "IMMEDIATELY PRECEDES",
             "IMMEDIATELY SUCCEEDS"]


def day(n):
    return (BASE + datetime.timedelta(days=n)).isoformat()


def lit(n):
    return "NULL" if n is None else "DATE '%s'" % day(n)


def expect(e, sql, expected):
    got = e.run(sql)
    if isinstance(expected, str):
        assert isinstance(got, tuple) and expected in got[2], (sql, got)
    elif isinstance(expected, int):
        assert isinstance(got, tuple) and got[1] == expected, (sql, got)
    else:
        assert got == expected, (sql, got, expected)


def lt(a, b):
    return None if a is None or b is None else a < b


def le(a, b):
    return None if a is None or b is None else a <= b


def eq(a, b):
    return None if a is None or b is None else a == b


def and3(a, b):
    if a is False or b is False:
        return False
    return None if a is None or b is None else True


def relation(name, x, y):
    """x and y are (start, end); y may be a point (start, None, True)."""
    (s1, e1), (s2, e2) = x, y[:2]
    if name == "OVERLAPS":
        return and3(lt(s1, e2), lt(s2, e1))
    if name == "EQUALS":
        return and3(eq(s1, s2), eq(e1, e2))
    if name == "CONTAINS":
        if len(y) == 3:
            return and3(le(s1, s2), lt(s2, e1))
        return and3(le(s1, s2), le(e2, e1))
    if name == "PRECEDES":
        return le(e1, s2)
    if name == "SUCCEEDS":
        return le(e2, s1)
    if name == "IMMEDIATELY PRECEDES":
        return eq(e1, s2)
    return eq(s1, e2)


def predicates(library, rng, rounds):
    e = Engine(library)
    for sql in ["CREATE TABLE a (id INTEGER, s DATE, f DATE, PERIOD FOR p (s, f))",
                "CREATE TABLE b (id INTEGER, s DATE, f DATE, PERIOD FOR q (s, f))"]:
        assert e.run(sql) == []
    rows = {}
    for table in ("a", "b"):
        rows[table] = []
        for i in range(8):
            start = rng.randint(0, 20)
            rows[table].append((i, start, start + rng.randint(1, 8)))
        e.run("INSERT INTO %s VALUES %s" % (table, ", ".join("(%d, %s, %s)" % (i, lit(s), lit(f))
                                                             for i, s, f in rows[table])))
    count = 0
    for _ in range(rounds):
        name = rng.choice(RELATIONS)
        roll = rng.random()
        if roll < 0.5:
            sql = "SELECT a.id, b.id FROM a, b WHERE a.p %s b.q" % name
            expected = [(i, j) for i, s, f in rows["a"] for j, t, g in rows["b"]
                        if relation(name, (s, f), (t, g))]
        elif roll < 0.75:
            s = rng.choice([None] + list(range(0, 28)))
            f = rng.choice([None] + list(range(0, 28)))
            left = rng.random() < 0.5
            value = "PERIOD (%s, %s)" % (lit(s), lit(f))
            sql = ("SELECT id FROM a WHERE %s %s a.p" if left else "SELECT id FROM a WHERE a.p %s %s") % (
                (value, name) if left else (name, value))
            if s is not None and f is not None and s >= f:
                got = e.run(sql)
                if rows["a"]:
                    assert isinstance(got, tuple) and "invalid period value" in got[2], (sql, got)
                count += 1
                continue
            expected = [(i,) for i, t, g in rows["a"]
                        if (relation(name, (s, f), (t, g)) if left else relation(name, (t, g), (s, f)))]
        else:
            point = rng.choice([None] + list(range(0, 28)))
            sql = "SELECT id FROM a WHERE p CONTAINS %s" % lit(point)
            expected = [(i,) for i, t, g in rows["a"] if relation("CONTAINS", (t, g), (point, None, True))]
        got = e.run(sql)
        assert sorted(got) == sorted(expected), (sql, got, expected)
        count += 1
    return count


class Temporal:
    """k: the primary key with the period; n: a UNIQUE key with it."""

    def __init__(self, library, rng):
        self.e = Engine(library)
        self.rng = rng
        self.rows = []
        self.stats = collections.Counter()
        assert self.e.run("CREATE TABLE t (k INTEGER, n INTEGER, s DATE, f DATE, v INTEGER, PERIOD FOR p (s, f), "
                          "PRIMARY KEY (k, p WITHOUT OVERLAPS), UNIQUE (n, p WITHOUT OVERLAPS))") == []

    @staticmethod
    def problems(rows):
        """The messages the statement may fail with; none when it holds."""
        if any(r[2] >= r[3] for r in rows):
            return ["must start before it ends"]
        found = []
        for key, name in ((0, "t_pkey"), (1, "t_n_key")):
            groups = collections.defaultdict(list)
            for r in rows:
                if r[key] is not None:
                    groups[r[key]].append(r)
            for group in groups.values():
                group.sort(key=lambda r: r[2])
                if any(y[2] < x[3] for x, y in zip(group, group[1:])):
                    found.append("constraint " + name)
                    break
        return found

    def statement(self):
        rng = self.rng
        roll = rng.random()
        if roll < 0.45 or not self.rows:
            new = []
            for _ in range(rng.randint(1, 3)):
                s = rng.randint(0, 30)
                f = s + rng.choice([-1, 0] + [rng.randint(1, 6)] * 10)
                new.append((rng.randint(0, 3), rng.choice([None, rng.randint(0, 5)]), s, f, rng.randint(0, 9)))
            sql = "INSERT INTO t VALUES " + ", ".join(
                "(%d, %s, %s, %s, %d)" % (k, "NULL" if n is None else n, lit(s), lit(f), v) for k, n, s, f, v in new)
            return sql, self.rows + new, "insert"
        if roll < 0.75:
            k = rng.randint(0, 3)
            shift = rng.randint(-3, 3)
            grow = rng.randint(-2, 2)
            sql = "UPDATE t SET s = s + %d, f = f + %d WHERE k = %d" % (shift, shift + grow, k)
            after = [(r[0], r[1], r[2] + shift, r[3] + shift + grow, r[4]) if r[0] == k else r for r in self.rows]
            return sql, after, "update"
        if roll < 0.85:
            v = rng.randint(0, 9)
            k = rng.randint(0, 3)
            sql = "UPDATE t SET k = %d WHERE v = %d" % (k, v)
            return sql, [(k,) + r[1:] if r[4] == v else r for r in self.rows], "rekey"
        v = rng.randint(0, 9)
        return "DELETE FROM t WHERE v = %d" % v, [r for r in self.rows if r[4] != v], "delete"

    def round(self):
        sql, after, kind = self.statement()
        got = self.e.run(sql)
        problems = self.problems(after)
        if problems:
            assert isinstance(got, tuple) and got[1] == -8 and any(p in got[2] for p in problems), \
                (sql, got, problems)
            self.stats["refused"] += 1
        else:
            assert got == [], (sql, got)
            self.rows = after
            self.stats[kind] += 1
        mine = sorted(self.e.run("SELECT k, n, s, f, v FROM t"), key=repr)
        model = sorted([(k, n, day(s), day(f), v) for k, n, s, f, v in self.rows], key=repr)
        assert mine == model, (sql, mine, model)


def overlaps(library, rng, rounds):
    runner = Temporal(library, rng)
    for _ in range(rounds):
        runner.round()
    return runner.stats


def fixed(library):
    e = Engine(library)
    count = 0

    def case(sql, expected):
        nonlocal count
        expect(e, sql, expected)
        count += 1

    for sql, error in [
            ("CREATE TABLE bad (a DATE, b TIMESTAMP, PERIOD FOR p (a, b))", "both DATE or both TIMESTAMP"),
            ("CREATE TABLE bad (a TIMESTAMP(2), b TIMESTAMP(3), PERIOD FOR p (a, b))", "of one precision"),
            ("CREATE TABLE bad (a DATE, b TIMESTAMP(0), PERIOD FOR p (a, b))", "both DATE or both TIMESTAMP"),
            ("CREATE TABLE bad (a INTEGER, b INTEGER, PERIOD FOR p (a, b))", "both DATE or both TIMESTAMP"),
            ("CREATE TABLE bad (a DATE, b DATE, PERIOD FOR a (a, b))", "a period and a column have the same name"),
            ("CREATE TABLE bad (a DATE, b DATE, PERIOD FOR p (a, a))", "a period needs two different columns"),
            ("CREATE TABLE bad (a DATE, b DATE, PERIOD FOR p (a, z))", "unknown period column"),
            ("CREATE TABLE bad (a DATE, b DATE, PERIOD FOR p (a, b), PERIOD FOR q (a, b))", "at most one"),
            ("CREATE TABLE bad (a DATE, b DATE, PERIOD FOR SYSTEM_TIME (a, b))", "system versioning needs ROW START"),
            ("CREATE TABLE bad (a DATE, b DATE, CONSTRAINT c PERIOD FOR p (a, b))", "a period has no constraint name"),
            ("CREATE TABLE bad (k INTEGER, a DATE, b DATE, PERIOD FOR p (a, b), UNIQUE (k, q WITHOUT OVERLAPS))",
             "WITHOUT OVERLAPS names the table's period"),
            ("CREATE TABLE bad (k INTEGER, a DATE, b DATE, UNIQUE (k, p WITHOUT OVERLAPS))",
             "WITHOUT OVERLAPS names the table's period"),
            ("CREATE TABLE bad (k INTEGER, a DATE, b DATE, PERIOD FOR p (a, b), PRIMARY KEY (p WITHOUT OVERLAPS))",
             "WITHOUT OVERLAPS needs another key column"),
            ("CREATE TABLE bad (k INTEGER, a DATE, b DATE, PERIOD FOR p (a, b), UNIQUE (p WITHOUT OVERLAPS, k))",
             "WITHOUT OVERLAPS ends the key")]:
        case(sql, error)
    case("CREATE TABLE c (id INTEGER, vf TIMESTAMP(0), vt TIMESTAMP(0), amount INTEGER, PERIOD FOR validity (vf, vt), "
         "PRIMARY KEY (id, validity WITHOUT OVERLAPS))", [])
    case("SELECT * FROM information_schema.periods", [("dsadb", "public", "c", "validity", "vf", "vt")])
    case("SELECT constraint_name, constraint_type FROM information_schema.table_constraints WHERE table_name = 'c'",
         [("c_pkey", "PRIMARY KEY")])
    case("SELECT column_name, is_nullable FROM information_schema.columns WHERE table_name = 'c'",
         [("id", "NO"), ("vf", "NO"), ("vt", "NO"), ("amount", "YES")])
    case("INSERT INTO c VALUES (1, TIMESTAMP '2020-01-01 00:00:00', TIMESTAMP '2020-01-01 12:00:00', 1), "
         "(1, TIMESTAMP '2020-01-01 12:00:00', TIMESTAMP '2020-01-02 00:00:00', 2)", [])
    case("INSERT INTO c VALUES (1, TIMESTAMP '2020-01-01 11:59:59', TIMESTAMP '2020-01-01 12:00:00', 3)",
         "overlapping periods of one key violate PRIMARY KEY constraint c_pkey")
    case("INSERT INTO c VALUES (1, TIMESTAMP '2020-01-03 00:00:00', TIMESTAMP '2020-01-03 00:00:00', 3)",
         "period validity must start before it ends")
    case("INSERT INTO c VALUES (1, NULL, TIMESTAMP '2020-01-03 00:00:00', 3)", "violates not-null constraint")
    # Column changes keep the period's columns.
    case("ALTER TABLE c DROP COLUMN vf", "column is used by a period")
    case("ALTER TABLE c DROP COLUMN vt", "column is used by a period")
    case("ALTER TABLE c ALTER COLUMN vt DROP NOT NULL", "period columns are NOT NULL")
    case("ALTER TABLE c DROP COLUMN amount", [])
    case("ALTER TABLE c ADD COLUMN note TEXT", [])
    case("SELECT id, validity CONTAINS TIMESTAMP '2020-01-01 12:00:00' FROM c ORDER BY vf", [(1, False), (1, True)])
    case("CREATE TABLE early (x INTEGER, s DATE, f DATE, PERIOD FOR p (s, f))", [])
    case("ALTER TABLE early DROP COLUMN x", [])
    case("INSERT INTO early VALUES (DATE '2020-01-02', DATE '2020-01-01')", "period p must start before it ends")
    case("SELECT * FROM information_schema.periods WHERE table_name = 'early'",
         [("dsadb", "public", "early", "p", "s", "f")])
    case("BEGIN", [])
    case("ALTER TABLE early ADD COLUMN y INTEGER", [])
    case("ROLLBACK", [])
    # A dropped column comes back where it was, and the period with it.
    case("CREATE TABLE undone (x INTEGER, y INTEGER, s DATE, f DATE, PERIOD FOR p (s, f))", [])
    for column in ("y", "x"):
        case("BEGIN", [])
        case("ALTER TABLE undone DROP COLUMN %s" % column, [])
        case("SELECT start_column_name, end_column_name FROM information_schema.periods WHERE table_name = 'undone'",
             [("s", "f")])
        case("ROLLBACK", [])
        case("SELECT start_column_name, end_column_name FROM information_schema.periods WHERE table_name = 'undone'",
             [("s", "f")])
        case("INSERT INTO undone VALUES (1, 2, DATE '2020-01-02', DATE '2020-01-01')", "period p must start before it ends")
        case("INSERT INTO undone VALUES (1, 2, DATE '2020-01-01', DATE '2020-01-02')", [])
        case("SELECT COUNT(*) FROM undone WHERE p CONTAINS DATE '2020-01-01'", [(1 if column == "y" else 2,)])
    # Period predicates: names, qualified names, PERIOD values, points.
    case("CREATE TABLE r (id INTEGER, s DATE, f DATE, PERIOD FOR p (s, f))", [])
    case("INSERT INTO r VALUES (1, DATE '2020-01-01', DATE '2020-06-01'), (2, DATE '2020-05-01', DATE '2021-01-01'), "
         "(3, DATE '2021-01-01', DATE '2022-01-01')", [])
    case("SELECT id FROM r WHERE EXISTS (SELECT 1 FROM r AS d WHERE d.id <> r.id AND d.p OVERLAPS r.p) ORDER BY 1",
         [(1,), (2,)])
    # A semi join's table is out of sight after the join: p is r's alone.
    case("SELECT r.id FROM r SEMI JOIN r AS other ON other.id <> r.id AND other.p OVERLAPS r.p "
         "WHERE p CONTAINS DATE '2020-05-15' ORDER BY 1", [(1,), (2,)])
    case("SELECT r.id FROM r SEMI JOIN r AS other ON other.id <> r.id AND p OVERLAPS r.p", "ambiguous period")
    case("SELECT r.id, (SELECT COUNT(*) FROM r AS d WHERE r.p CONTAINS d.s) FROM r ORDER BY 1",
         [(1, 2), (2, 1), (3, 1)])
    case("SELECT r.id FROM r, LATERAL (SELECT 1 AS one FROM r AS d WHERE d.p PRECEDES r.p) AS x ORDER BY 1",
         [(3,), (3,)])
    case("SELECT a.id, b.id FROM r AS a JOIN r AS b ON a.p IMMEDIATELY PRECEDES b.p", [(2, 3)])
    case("SELECT id FROM r WHERE p CONTAINS s ORDER BY 1", [(1,), (2,), (3,)])
    case("SELECT id FROM r WHERE p CONTAINS f", [])
    case("SELECT id FROM r WHERE p EQUALS PERIOD (DATE '2021-01-01', DATE '2022-01-01')", [(3,)])
    case("SELECT id FROM r WHERE PERIOD (DATE '2020-05-15', DATE '2020-05-16') OVERLAPS p ORDER BY 1", [(1,), (2,)])
    case("SELECT PERIOD (DATE '2020-01-02', DATE '2020-01-01') OVERLAPS PERIOD (DATE '2020-01-01', DATE '2020-01-03')",
         "invalid period value")
    case("SELECT PERIOD (DATE '2020-01-01', DATE '2020-01-03') OVERLAPS PERIOD (DATE '2020-01-02', DATE '2020-01-02')",
         "invalid period value")
    case("SELECT PERIOD (NULL, DATE '2020-01-03') PRECEDES PERIOD (DATE '2020-01-04', DATE '2020-01-05')", [(True,)])
    case("SELECT PERIOD (DATE '2020-01-01', TIMESTAMP '2020-01-01 10:00:00') CONTAINS "
         "TIMESTAMP '2020-01-01 09:59:59'", [(True,)])
    case("SELECT PERIOD (1, 2) OVERLAPS PERIOD (1, 2)", "a period predicate compares dates or timestamps")
    case("SELECT PERIOD (DATE '2020-01-01', DATE '2020-02-01')", "a PERIOD value needs a period predicate")
    case("SELECT id FROM r WHERE nope OVERLAPS p", "unknown period")
    case("SELECT id FROM r WHERE p OVERLAPS 5", "expected a period")
    case("SELECT id FROM r WHERE p IMMEDIATELY OVERLAPS p", -4)
    case("SELECT 1 FROM r AS a, r AS b WHERE a.p IMMEDIATELY b.p", -4)
    case("SELECT 1 FROM r AS a, r AS b WHERE p OVERLAPS p", "ambiguous period")
    case("SELECT p FROM r", "unknown column")
    grouped = "GROUP BY p OVERLAPS PERIOD (DATE '2020-05-15', DATE '2021-02-01')"
    case("SELECT p OVERLAPS PERIOD (DATE '2020-05-15', DATE '2021-02-01'), COUNT(*) FROM r " + grouped,
         [(True, 3)])
    case("SELECT p PRECEDES PERIOD (DATE '2020-05-15', DATE '2021-02-01'), COUNT(*) FROM r " + grouped,
         "column must be grouped or aggregated")
    case('CREATE TABLE quoted ("s""x" DATE, "F" DATE, PERIOD FOR p ("s""x", "F"))', [])
    case("INSERT INTO quoted VALUES (DATE '2020-01-02', DATE '2020-01-01')", "period p must start before it ends")
    case("INSERT INTO quoted VALUES (DATE '2020-01-01', DATE '2020-01-02')", [])
    case("CREATE VIEW rv AS SELECT * FROM r WHERE p CONTAINS DATE '2020-05-15'", [])
    case("SELECT id FROM rv ORDER BY 1", [(1,), (2,)])
    case("SELECT id FROM rv WHERE p CONTAINS DATE '2020-05-15'", "unknown period")
    # WITHOUT OVERLAPS keys are no plain keys.
    case("CREATE TABLE booking (room INTEGER, s DATE, f DATE, PERIOD FOR p (s, f), "
         "PRIMARY KEY (room, p WITHOUT OVERLAPS))", [])
    case("INSERT INTO booking VALUES (1, DATE '2020-01-01', DATE '2020-01-05'), (1, DATE '2020-01-05', DATE '2020-01-09')",
         [])
    case("UPDATE booking SET s = s + 1, f = f + 1 WHERE room = 1", [])
    case("SELECT s FROM booking WHERE room = 1 ORDER BY s", [("2020-01-02",), ("2020-01-06",)])
    case("CREATE TABLE refs (room INTEGER REFERENCES booking)", "a foreign key cannot reference a WITHOUT OVERLAPS key")
    case("CREATE TABLE refs (room INTEGER REFERENCES booking (room))", "not a PRIMARY KEY or UNIQUE constraint")
    case("INSERT INTO booking VALUES (1, DATE '2020-01-01', DATE '2020-01-02') ON CONFLICT (room) DO NOTHING",
         "there is no unique or exclusion constraint matching the ON CONFLICT specification")
    case("INSERT INTO booking VALUES (1, DATE '2020-01-01', DATE '2020-01-02') ON CONFLICT DO UPDATE SET room = 2",
         "DO UPDATE needs a conflict target or a primary key")
    case("INSERT INTO booking VALUES (1, DATE '2020-01-01', DATE '2020-01-03') ON CONFLICT DO NOTHING",
         "overlapping periods")
    # Upserts are checked when they are done, like any change.
    case("CREATE TABLE upserted (id INTEGER PRIMARY KEY, k INTEGER, s DATE, f DATE, PERIOD FOR p (s, f), "
         "UNIQUE (k, p WITHOUT OVERLAPS))", [])
    case("INSERT INTO upserted VALUES (1, 1, DATE '2020-01-01', DATE '2020-01-05'), "
         "(2, 1, DATE '2020-01-05', DATE '2020-01-09')", [])
    case("INSERT INTO upserted VALUES (2, 1, DATE '2020-01-03', DATE '2020-01-09') "
         "ON CONFLICT (id) DO UPDATE SET s = excluded.s", "overlapping periods")
    case("INSERT INTO upserted VALUES (3, 1, DATE '2020-01-04', DATE '2020-01-06') "
         "ON CONFLICT (id) DO UPDATE SET s = excluded.s", "overlapping periods")
    case("INSERT INTO upserted VALUES (2, 1, DATE '2020-01-06', DATE '2020-01-09'), (3, 1, DATE '2020-01-05', "
         "DATE '2020-01-06') ON CONFLICT (id) DO UPDATE SET s = excluded.s", [])
    case("SELECT id, s, f FROM upserted ORDER BY s", [(1, "2020-01-01", "2020-01-05"), (3, "2020-01-05", "2020-01-06"),
                                                     (2, "2020-01-06", "2020-01-09")])
    case("CREATE TABLE child (room INTEGER UNIQUE, n INTEGER)", [])
    case("CREATE TABLE temporal_child (room INTEGER REFERENCES child (room) ON UPDATE CASCADE, s DATE, f DATE, "
         "PERIOD FOR p (s, f), PRIMARY KEY (room, p WITHOUT OVERLAPS))", [])
    case("INSERT INTO child VALUES (1, 0), (2, 0)", [])
    case("INSERT INTO temporal_child VALUES (1, DATE '2020-01-01', DATE '2020-02-01'), "
         "(2, DATE '2020-01-15', DATE '2020-03-01')", [])
    case("DELETE FROM child WHERE room = 1", "violates foreign key constraint")
    case("UPDATE child SET room = 3 WHERE room = 2", [])
    case("SELECT room FROM temporal_child ORDER BY 1", [(1,), (3,)])
    case("UPDATE child SET room = 1 WHERE room = 3", "duplicate key")
    case("DELETE FROM child WHERE room = 1 AND n = 0 AND FALSE", [])
    # Referential actions are checked with the statement: SET DEFAULT can
    # make two periods of one key meet.
    case("CREATE TABLE guest (id INTEGER PRIMARY KEY)", [])
    case("CREATE TABLE visit (g INTEGER DEFAULT 0 REFERENCES guest (id) ON UPDATE CASCADE ON DELETE SET DEFAULT, "
         "s DATE, f DATE, PERIOD FOR p (s, f), UNIQUE (g, p WITHOUT OVERLAPS))", [])
    case("INSERT INTO guest VALUES (0), (1), (2), (3)", [])
    case("INSERT INTO visit VALUES (1, DATE '2020-01-01', DATE '2020-02-01'), "
         "(2, DATE '2020-01-15', DATE '2020-03-01'), (3, DATE '2020-03-01', DATE '2020-04-01')", [])
    case("DELETE FROM guest WHERE id = 1", [])
    case("DELETE FROM guest WHERE id = 2", "overlapping periods of one key violate UNIQUE constraint visit_g_key")
    case("UPDATE guest SET id = 4 WHERE id = 3", [])
    case("SELECT g FROM visit ORDER BY s", [(0,), (2,), (4,)])
    # The actions a keyed table's change sets off write other tables, whose
    # rows are not the keyed table's.
    case("CREATE TABLE slot (n INTEGER UNIQUE, k INTEGER, s DATE, f DATE, PERIOD FOR p (s, f), "
         "UNIQUE (k, p WITHOUT OVERLAPS))", [])
    case("CREATE TABLE note (n INTEGER REFERENCES slot (n) ON UPDATE CASCADE)", [])
    case("INSERT INTO slot VALUES (1, 1, DATE '2020-01-01', DATE '2020-02-01'), "
         "(2, 1, DATE '2020-02-01', DATE '2020-03-01')", [])
    case("INSERT INTO note VALUES " + ", ".join("(%d)" % (1 + i % 2) for i in range(40)), [])
    case("UPDATE slot SET n = 3 WHERE n = 2", [])
    case("UPDATE slot SET n = 4, f = f + 1 WHERE n = 1", "overlapping periods")
    case("SELECT n, COUNT(*) FROM note GROUP BY n ORDER BY n", [(1, 20), (3, 20)])
    case("CREATE TABLE late (k INTEGER, s DATE, f DATE, PERIOD FOR p (s, f))", [])
    case("INSERT INTO late VALUES (1, DATE '2020-01-01', DATE '2020-02-01'), (1, DATE '2020-01-15', DATE '2020-03-01')",
         [])
    case("ALTER TABLE late ADD CONSTRAINT lk UNIQUE (k, p WITHOUT OVERLAPS)", "overlapping periods")
    case("ALTER TABLE late ADD CONSTRAINT lk UNIQUE (k, q WITHOUT OVERLAPS)", "WITHOUT OVERLAPS names the table's period")
    case("ALTER TABLE late ADD CONSTRAINT lk UNIQUE (p WITHOUT OVERLAPS)", "WITHOUT OVERLAPS needs another key column")
    case("UPDATE late SET s = DATE '2020-02-01' WHERE f = DATE '2020-03-01'", [])
    case("ALTER TABLE late ADD CONSTRAINT lk UNIQUE (k, p WITHOUT OVERLAPS)", [])
    case("INSERT INTO late VALUES (1, DATE '2020-01-31', DATE '2020-02-02')", "constraint lk")
    case("MERGE INTO late USING (SELECT 2 AS k UNION ALL SELECT 2) AS m ON late.k = m.k "
         "WHEN NOT MATCHED THEN INSERT VALUES (m.k, DATE '2020-01-01', DATE '2020-01-02')", "constraint lk")
    case("MERGE INTO late USING (SELECT 1 AS k) AS m ON late.k = m.k "
         "WHEN MATCHED THEN UPDATE SET f = f + 1", "constraint lk")
    case("SELECT COUNT(*) FROM late", [(2,)])
    case("ALTER TABLE late DROP CONSTRAINT lk", [])
    case("INSERT INTO late VALUES (1, DATE '2020-01-31', DATE '2020-02-02')", [])
    # A statement that writes several tables: only the keyed table's rows
    # are checked, and the rows a trigger writes elsewhere are not its rows.
    case("CREATE TABLE stay (k INTEGER, s DATE, f DATE, PERIOD FOR p (s, f), UNIQUE (k, p WITHOUT OVERLAPS))", [])
    case("CREATE TABLE audit (n INTEGER)", [])
    case("INSERT INTO audit VALUES " + ", ".join("(%d)" % (100 + i) for i in range(40)), [])
    case("CREATE TRIGGER noted AFTER INSERT OR UPDATE ON stay FOR EACH ROW "
         "INSERT INTO audit VALUES (1000 + (SELECT COUNT(*) FROM audit))", [])
    case("CREATE TABLE empty (k INTEGER, s DATE, f DATE, PERIOD FOR p (s, f))", [])
    case("ALTER TABLE empty ADD UNIQUE (k, p WITHOUT OVERLAPS)", [])
    case("CREATE TRIGGER mirror AFTER INSERT ON audit FOR EACH ROW "
         "INSERT INTO empty VALUES (NEW.n, DATE '2020-01-01', DATE '2020-01-02')", [])
    case("INSERT INTO stay VALUES (1, DATE '2020-01-01', DATE '2020-02-01')", [])
    case("INSERT INTO stay VALUES (1, DATE '2020-02-01', DATE '2020-03-01'), (2, DATE '2020-01-15', DATE '2020-02-15')",
         [])
    case("INSERT INTO stay VALUES (1, DATE '2020-02-15', DATE '2020-02-16')", "overlapping periods")
    case("UPDATE stay SET f = f + 1 WHERE k = 1 AND s = DATE '2020-01-01'", "overlapping periods")
    case("UPDATE stay SET k = 3 WHERE k = 2", [])
    case("INSERT INTO stay VALUES (3, DATE '2020-01-01', DATE '2020-01-16')", "overlapping periods")
    case("INSERT INTO audit VALUES (99)", [])
    case("INSERT INTO audit VALUES (99)", "overlapping periods")
    case("SELECT COUNT(*) FROM stay", [(3,)])
    # MERGE deletes before it inserts: the deletes do not hide the inserts.
    merge = ("MERGE INTO stay USING (SELECT 1 AS k UNION ALL SELECT 5) AS m "
             "ON stay.k = m.k AND stay.s = DATE '2020-01-01' WHEN MATCHED THEN DELETE "
             "WHEN NOT MATCHED THEN INSERT VALUES (3, DATE '2020-02-%s', DATE '2020-02-20')")
    case(merge % "01", "overlapping periods")
    case(merge % "15", [])
    case("SELECT k, s FROM stay ORDER BY k, s", [(1, "2020-02-01"), (3, "2020-01-15"), (3, "2020-02-15")])
    case("SELECT COUNT(*), COUNT(DISTINCT k), MIN(k), MAX(k) FROM empty", [(6, 6, 99, 1045)])
    return count


def live(library):
    """Periods and WITHOUT OVERLAPS keys survive the log, a checkpoint and
    reopening."""
    e = Engine(library)
    lib = e.lib
    lib.db_open_live.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_live.restype = C.c_int
    assert lib.db_close(e.db) == 0
    e.db = None
    path = tempfile.mkdtemp(prefix="dsadb-periods-")
    try:
        def reopen():
            if e.db:
                assert lib.db_close(e.db) == 0
            e.db = C.c_void_p()
            assert lib.db_open_live(None, path.encode(), C.byref(e.db)) == 0
        reopen()
        for sql in ["CREATE TABLE b (x INTEGER, room INTEGER, s DATE, f DATE, PERIOD FOR p (s, f), "
                    "PRIMARY KEY (room, p WITHOUT OVERLAPS))",
                    "INSERT INTO b VALUES (0, 1, DATE '2020-01-01', DATE '2020-01-05')",
                    "CREATE TABLE l (k INTEGER, s DATE, f DATE, PERIOD FOR q (s, f))",
                    "INSERT INTO l VALUES (9, DATE '2020-01-01', DATE '2020-01-02'), "
                    "(9, DATE '2020-01-02', DATE '2020-01-03')",
                    "ALTER TABLE l ADD CONSTRAINT lk UNIQUE (k, q WITHOUT OVERLAPS)",
                    "CREATE TABLE ts (k INTEGER, a TIMESTAMP(3), z TIMESTAMP(3), PERIOD FOR w (a, z), "
                    "UNIQUE (k, w WITHOUT OVERLAPS))",
                    "INSERT INTO ts VALUES (1, TIMESTAMP '2020-01-01 00:00:00.000', TIMESTAMP '2020-01-01 00:00:00.001')",
                    "ALTER TABLE b DROP COLUMN x"]:
            assert e.run(sql) == [], sql
        for step in range(3):
            reopen()
            expect(e, "SELECT table_name, period_name, start_column_name, end_column_name FROM "
                      "information_schema.periods ORDER BY 1",
                   [("b", "p", "s", "f"), ("l", "q", "s", "f"), ("ts", "w", "a", "z")])
            expect(e, "INSERT INTO b VALUES (1, DATE '2020-01-04', DATE '2020-01-06')", "overlapping periods")
            expect(e, "INSERT INTO l VALUES (1, DATE '2020-01-04', DATE '2020-01-03')", "period q must start")
            assert e.run("INSERT INTO l VALUES (%d, DATE '2020-01-01', DATE '2020-01-02')" % step) == []
            assert e.run("INSERT INTO l VALUES (%d, DATE '2020-01-02', DATE '2020-01-03')" % step) == []
            expect(e, "INSERT INTO l VALUES (%d, DATE '2020-01-01', DATE '2020-01-03')" % step,
                   "overlapping periods of one key violate UNIQUE constraint lk")
            expect(e, "INSERT INTO ts VALUES (1, TIMESTAMP '2020-01-01 00:00:00.000', "
                      "TIMESTAMP '2020-01-01 00:00:00.002')", "overlapping periods")
            assert e.run("INSERT INTO ts VALUES (%d, TIMESTAMP '2020-01-01 00:00:00.000', "
                         "TIMESTAMP '2020-01-01 00:00:00.002')" % (step + 2)) == []
            expect(e, "SELECT COUNT(*) FROM b WHERE p CONTAINS DATE '2020-01-04'", [(1,)])
            if step == 1:
                assert e.run("CHECKPOINT") == []
        assert lib.db_close(e.db) == 0
    finally:
        shutil.rmtree(path)
    return 3


def corrupt(library):
    """A stored period needs two NOT NULL datetime columns of one type, no
    column with its name, and a WITHOUT OVERLAPS key a period."""
    e = Engine(library)
    lib = e.lib
    lib.db_save_snapshot.argtypes = [C.c_void_p, C.c_char_p]
    lib.db_save_snapshot.restype = C.c_int
    lib.db_open_snapshot.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_snapshot.restype = C.c_int
    for sql in ["CREATE TABLE tp (kk INTEGER, ss DATE, ff DATE, oo DATE, n1 INTEGER NOT NULL, n2 INTEGER NOT NULL, "
                "t3 TIMESTAMP(3) NOT NULL, t6 TIMESTAMP(6) NOT NULL, t0 TIMESTAMP(0) NOT NULL, PERIOD FOR pp (ss, ff), "
                "CONSTRAINT ku UNIQUE (kk, pp WITHOUT OVERLAPS))",
                "INSERT INTO tp VALUES (1, DATE '2020-01-01', DATE '2020-01-02', NULL, 1, 2, "
                "TIMESTAMP '2020-01-01 00:00:00', TIMESTAMP '2020-01-01 00:00:01', TIMESTAMP '2020-01-01 00:00:02')"]:
        assert e.run(sql) == [], sql
    path = tempfile.mktemp(prefix="dsadb-periods-", suffix=".snap")

    def opened(bad):
        bad = bytearray(bad)
        for page in range(0, len(bad), 4096):
            crc = zlib.crc32(bytes(bad[page:page + 4092])) & 0xFFFFFFFF
            bad[page + 4092:page + 4096] = crc.to_bytes(4, "little")
        open(path, "wb").write(bytes(bad))
        db = C.c_void_p()
        status = lib.db_open_snapshot(None, path.encode(), C.byref(db))
        if status == 0:
            assert lib.db_close(db) == 0
        return status

    try:
        assert lib.db_save_snapshot(e.db, path.encode()) == 0
        image = bytearray(open(path, "rb").read())
        assert len(image) == 4096
        variants = [
            (b"\x02pp\x01\x02", b"\x02pp\x01\x01"),      # one column twice
            (b"\x02pp\x01\x02", b"\x02pp\x01\x09"),      # a column past the table
            (b"\x02pp\x01\x02", b"\x02pp\x09\x02"),      # a start past the table
            (b"\x02pp\x01\x02", b"\x02pp\x00\x02"),      # a nullable INTEGER column
            (b"\x02pp\x01\x02", b"\x02pp\x04\x05"),      # NOT NULL INTEGER columns
            (b"\x02pp\x01\x02", b"\x02pp\x01\x06"),      # a DATE and a TIMESTAMP(3)
            (b"\x02pp\x01\x02", b"\x02pp\x01\x08"),      # a DATE and a TIMESTAMP(0)
            (b"\x02pp\x01\x02", b"\x02pp\x06\x07"),      # timestamps of two precisions
            (b"\x02pp\x01\x02", b"\x02pp\x01\x03"),      # a nullable end
            (b"\x02pp\x01\x02", b"\x02pp\x03\x02"),      # a nullable start
            (b"\x02pp\x01\x02", b"\x02kk\x01\x02"),      # a column's name
            (b"\x02pp\x01\x02", b"\x02t0\x01\x02"),      # the last column's name
            (b"\x02ku\x08", b"\x02ku\x0a"),              # WITHOUT OVERLAPS on an index
            (b"\x02ku\x08", b"\x02ku\x0e"),              # ... and the primary key
            (b"\x02ku\x08", b"\x02ku\x18"),              # ... DEFERRABLE
            (b"\x02ku\x08", b"\x02ku\x48"),              # INCLUDE columns past the table
            (b"\x02ku\x08", b"\x02ku\x88"),              # an unknown flag
            (b"\x00\x00\x01\x20\x02ku", b"\x00\x00\x01\x60\x02ku"),  # an unknown section
        ]
        for old, new in variants:
            at = image.find(old)
            assert at >= 0 and image.find(old, at + 1) < 0, old
            bad = bytearray(image)
            bad[at:at + len(old)] = new
            assert opened(bad) == -13, new
        # Without the period section (and the page five bytes shorter): a
        # plain key loads, a WITHOUT OVERLAPS key does not.
        section = b"\x00\x00\x01\x20\x02ku\x08\x01\x00\x02pp\x01\x02"
        at = image.find(section)
        assert at >= 0
        used = int.from_bytes(image[12:16], "little")
        for flag, status in ((b"\x00", 0), (b"\x08", -13)):
            bad = (image[:at] + b"\x00\x00\x01\x00\x02ku" + flag + b"\x01\x00" +
                   image[at + len(section):4092] + bytes(5) + image[4092:])
            bad[12:16] = (used - 5).to_bytes(4, "little")
            assert opened(bad) == status, flag
        assert opened(image) == 0
    finally:
        os.remove(path)
    return len(variants) + 2


def main():
    library = sys.argv[1] if len(sys.argv) > 1 else "build/libdsadb.so"
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 2000
    rng = random.Random(20261211)
    checked = predicates(library, rng, rounds)
    totals = collections.Counter()
    for seed in range(4):
        totals.update(overlaps(library, random.Random(seed), rounds // 4))
    count = fixed(library) + live(library) + corrupt(library)
    print("periods: %d predicates; %d inserts, %d updates, %d rekeys, %d deletes, %d refused; %d fixed cases" %
          (checked, totals["insert"], totals["update"], totals["rekey"], totals["delete"], totals["refused"], count))


if __name__ == "__main__":
    main()
