#!/usr/bin/env python3
"""UPDATE and DELETE ... FOR PORTION OF (SQL:2011), and correlation names
in UPDATE and DELETE.

Random statements on an application-time table, with and without a
WITHOUT OVERLAPS key, are compared with a Python model: each row that
meets the WHERE clause and whose period overlaps [FROM, TO) is narrowed to
the bounds and changed (UPDATE) or removed (DELETE), and the parts of its
period before FROM and after TO are inserted again with the old values.
The model checks the rows, the reported row count (leftovers excluded)
and RETURNING, and refuses a statement wholly when the key would overlap
or FROM is not before TO. Fixed cases cover triggers, generated columns,
CHECK and foreign keys on the leftovers, TIMESTAMP periods, parameters,
delta tables, correlation names (subqueries, views, INSTEAD OF triggers),
rollback and persistence."""
import ctypes as C
import datetime
import decimal
import os
import random
import shutil
import sys
import tempfile

from windows import Batch, Engine

BASE = datetime.date(2020, 1, 1)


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


def setup(lib):
    lib.db_changes.argtypes = [C.c_void_p]
    lib.db_changes.restype = C.c_size_t
    lib.db_bind_date.argtypes = [C.c_void_p, C.c_size_t, C.c_char_p]
    lib.db_bind_date.restype = C.c_int
    lib.db_bind_null.argtypes = [C.c_void_p, C.c_size_t]
    lib.db_bind_null.restype = C.c_int
    lib.db_bind_integer.argtypes = [C.c_void_p, C.c_size_t, C.c_long]
    lib.db_bind_integer.restype = C.c_int
    lib.db_reset.argtypes = [C.c_void_p]
    lib.db_reset.restype = None


def fetch(e, stmt):
    """Every row of an executed statement, as Engine.run reads them."""
    lib = e.lib
    rows = []
    batch = C.POINTER(Batch)()
    while True:
        status = lib.db_next(stmt, C.byref(batch))
        if status == 2:
            return rows
        if status != 1:
            return ("error", status, e.error()[1])
        b = batch.contents
        for r in range(b.row_count):
            row = []
            for c in range(b.column_count):
                v = b.columns[c]
                if not v.valid[r]:
                    row.append(None)
                elif v.type in (3, 6, 7, 8, 10, 11):
                    t = v.texts[r]
                    row.append(C.string_at(t.data, t.size).decode())
                elif v.type in (4, 5):
                    t = v.texts[r]
                    row.append(decimal.Decimal(C.string_at(t.data, t.size).decode()))
                elif v.type == 9:
                    t = v.texts[r]
                    row.append(float(C.string_at(t.data, t.size).decode()))
                elif v.type == 2:
                    row.append(bool(v.integers[r]))
                else:
                    row.append(v.integers[r])
            rows.append(tuple(row))


def changing(e, sql):
    """Run a change: (rows it returned, rows it changed) or an error."""
    lib = e.lib
    stmt = C.c_void_p()
    status = lib.db_prepare(e.db, sql.encode(), C.byref(stmt))
    if status != 0:
        return ("error", status, e.error()[1])
    try:
        status = lib.db_execute(stmt)
        if status != 0:
            return ("error", status, e.error()[1])
        rows = fetch(e, stmt)
        if isinstance(rows, tuple):
            return rows
        return rows, lib.db_changes(stmt)
    finally:
        lib.db_finalize(stmt)


class Model:
    """Rows (k, v, s, f) of the half-open period [s, f), days from BASE."""

    def __init__(self, keyed):
        self.keyed = keyed
        self.rows = []

    def valid(self, rows):
        if not self.keyed:
            return True
        by_key = {}
        for k, v, s, f in rows:
            if k is None:
                continue
            for s2, f2 in by_key.get(k, []):
                if s < f2 and s2 < f:
                    return False
            by_key.setdefault(k, []).append((s, f))
        return True


def truth(x):
    return x is True


def random_condition(rng):
    """SQL text and a model predicate over (k, v, s, f), three-valued."""
    choice = rng.randrange(7)
    if choice == 0:
        return "", lambda k, v, s, f: True
    if choice == 1:
        n = rng.randrange(4)
        return " WHERE k = %d" % n, lambda k, v, s, f, n=n: None if k is None else k == n
    if choice == 2:
        n = rng.randrange(-5, 30)
        return " WHERE v < %d" % n, lambda k, v, s, f, n=n: None if v is None else v < n
    if choice == 3:
        n = rng.randrange(40)
        return " WHERE s < %s" % lit(n), lambda k, v, s, f, n=n: s < n
    if choice == 4:
        a, b = rng.randrange(4), rng.randrange(4)
        return (" WHERE k IN (%d, %d) OR v IS NULL" % (a, b),
                lambda k, v, s, f, a=a, b=b: True if v is None else (None if k is None else k in (a, b)))
    if choice == 5:
        n = rng.randrange(40)
        return (" WHERE p CONTAINS %s" % lit(n), lambda k, v, s, f, n=n: s <= n < f)
    a, b = sorted(rng.sample(range(45), 2))
    return (" WHERE p OVERLAPS PERIOD (%s, %s)" % (lit(a), lit(b)),
            lambda k, v, s, f, a=a, b=b: s < b and a < f)


def random_value(rng):
    """A SET v = ... text and its model over the old v."""
    choice = rng.randrange(4)
    if choice == 0:
        n = rng.randrange(-3, 30)
        return "%d" % n, lambda v, n=n: n
    if choice == 1:
        n = rng.randrange(1, 9)
        return "v + %d" % n, lambda v, n=n: None if v is None else v + n
    if choice == 2:
        return "NULL", lambda v: None
    return "COALESCE(v, 0) * 2", lambda v: (v or 0) * 2


def row_text(row):
    k, v, s, f = row
    return "(%s, %s, %s, %s)" % ("NULL" if k is None else k, "NULL" if v is None else v, lit(s), lit(f))


def random_rounds(library, rounds, seed, keyed):
    rng = random.Random(seed)
    e = Engine(library)
    setup(e.lib)
    key = ", PRIMARY KEY (k, p WITHOUT OVERLAPS)" if keyed else ""
    expect(e, "CREATE TABLE t (k INTEGER, v INTEGER, s DATE, f DATE, PERIOD FOR p (s, f)%s)" % key, [])
    model = Model(keyed)
    stats = {"insert": 0, "update": 0, "delete": 0, "refused": 0, "leftovers": 0, "aliased": 0}
    for _ in range(rounds):
        op = rng.randrange(10)
        if op < 3 or len(model.rows) < 3:
            rows = []
            for _ in range(rng.randrange(1, 4)):
                s = rng.randrange(40)
                f = s + rng.randrange(1, 15)
                k = rng.randrange(4) if keyed or rng.random() < 0.9 else None
                v = rng.randrange(20) if rng.random() < 0.9 else None
                rows.append((k, v, s, f))
            sql = "INSERT INTO t VALUES " + ", ".join(row_text(r) for r in rows)
            after = model.rows + rows
            if model.valid(after):
                expect(e, sql, [])
                model.rows = after
                stats["insert"] += 1
            else:
                expect(e, sql, "overlapping periods")
                stats["refused"] += 1
        elif op < 9:
            kind = "update" if op < 6 else "delete"
            a = rng.randrange(-3, 45)
            b = a + rng.randrange(1, 20) if rng.random() < 0.95 else a - rng.randrange(0, 3)
            where, pred = random_condition(rng)
            returning = rng.random() < 0.4
            if kind == "update":
                text, setv = random_value(rng)
                newk = rng.randrange(4) if rng.random() < 0.2 else None
                sets = "v = " + text + (", k = %d" % newk if newk is not None else "")
                sql = "UPDATE t FOR PORTION OF p FROM %s TO %s SET %s%s" % (lit(a), lit(b), sets, where)
            else:
                sql = "DELETE FROM t FOR PORTION OF p FROM %s TO %s%s" % (lit(a), lit(b), where)
            if returning:
                sql += " RETURNING k, v, s, f"
            got = changing(e, sql)
            if a >= b:
                assert got[:2] == ("error", -6), (sql, got)
                stats["refused"] += 1
                continue
            kept, leftovers, returned = [], [], []
            for row in model.rows:
                k, v, s, f = row
                if not (truth(pred(k, v, s, f)) and s < b and a < f):
                    kept.append(row)
                    continue
                if kind == "update":
                    changed = (newk if newk is not None else k, setv(v), max(s, a), min(f, b))
                    kept.append(changed)
                    returned.append(changed)
                else:
                    returned.append(row)
                if s < a:
                    leftovers.append((k, v, s, a))
                if b < f:
                    leftovers.append((k, v, b, f))
            after = kept + leftovers
            if not model.valid(after):
                assert got[:2] == ("error", -8) and "overlapping periods" in got[2], (sql, got)
                stats["refused"] += 1
                continue
            assert not isinstance(got[0], str), (sql, got)
            rows, count = got
            assert count == len(returned), (sql, count, len(returned))
            if returning:
                expected = sorted(((k, v, day(s), day(f)) for k, v, s, f in returned), key=repr)
                assert sorted(rows, key=repr) == expected, (sql, rows, expected)
            else:
                assert rows == [], (sql, rows)
            model.rows = after
            stats[kind] += 1
            stats["leftovers"] += len(leftovers)
        else:
            # A plain change through a correlation name.
            n = rng.randrange(4)
            if rng.random() < 0.5:
                sql = "UPDATE t AS x SET v = x.v + 1 WHERE x.k = %d AND x.v IS NOT NULL" % n
                model.rows = [(k, v + 1 if k == n and v is not None else v, s, f) for k, v, s, f in model.rows]
            else:
                sql = "DELETE FROM t x WHERE x.k = %d AND x.v > 15" % n
                model.rows = [r for r in model.rows if not (r[0] == n and r[1] is not None and r[1] > 15)]
            expect(e, sql, [])
            stats["aliased"] += 1
        expected = sorted(((k, v, day(s), day(f)) for k, v, s, f in model.rows), key=repr)
        got = e.run("SELECT k, v, s, f FROM t")
        assert sorted(got, key=repr) == expected, (sql, got, expected)
    return stats


def fixed(library):
    """Triggers, generated columns, constraints, types, delta tables,
    correlation names and transactions."""
    e = Engine(library)
    setup(e.lib)
    count = [0]

    def case(sql, expected):
        expect(e, sql, expected)
        count[0] += 1

    # The example of the PostgreSQL manual, with a PERIOD instead of a range.
    case("CREATE TABLE products (product_no INTEGER, price DECIMAL(6,2), vf DATE, vt DATE, "
         "PERIOD FOR valid_at (vf, vt), PRIMARY KEY (product_no, valid_at WITHOUT OVERLAPS))", [])
    case("INSERT INTO products VALUES (5, 5.00, DATE '2020-01-01', DATE '2022-01-01'), "
         "(5, 8.00, DATE '2022-01-01', DATE '9999-12-31'), (6, 9.00, DATE '2021-01-01', DATE '2024-01-01')", [])
    case("UPDATE products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO DATE '2025-03-01' "
         "SET price = 12.00 WHERE product_no = 5", [])
    listing = "SELECT product_no, CAST(price AS TEXT), vf, vt FROM products ORDER BY product_no, vf"
    case(listing, [(5, "5.00", "2020-01-01", "2022-01-01"), (5, "8.00", "2022-01-01", "2023-09-01"),
                   (5, "12.00", "2023-09-01", "2025-03-01"), (5, "8.00", "2025-03-01", "9999-12-31"),
                   (6, "9.00", "2021-01-01", "2024-01-01")])
    case("DELETE FROM products FOR PORTION OF valid_at FROM DATE '2021-08-01' TO DATE '2023-09-01' "
         "WHERE product_no = 5", [])
    case(listing, [(5, "5.00", "2020-01-01", "2021-08-01"), (5, "12.00", "2023-09-01", "2025-03-01"),
                   (5, "8.00", "2025-03-01", "9999-12-31"), (6, "9.00", "2021-01-01", "2024-01-01")])
    # Bounds: constants of the period's type, FROM before TO, read once.
    for sql, error in [
            ("UPDATE products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO DATE '2023-09-01' SET price = 1",
             "invalid FOR PORTION OF bounds: FROM must precede TO"),
            ("UPDATE products FOR PORTION OF valid_at FROM DATE '2023-09-02' TO DATE '2023-09-01' SET price = 1",
             "FROM must precede TO"),
            ("DELETE FROM products FOR PORTION OF valid_at FROM NULL TO DATE '2023-09-01'", "FROM must precede TO"),
            ("DELETE FROM products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO NULL", "FROM must precede TO"),
            ("DELETE FROM products FOR PORTION OF valid_at FROM vf TO DATE '2023-09-01'",
             "FOR PORTION OF bounds cannot read rows"),
            ("DELETE FROM products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO DATE '2023-09-01' + CAST(ROW_ID() AS INTEGER)",
             "FOR PORTION OF bounds cannot read rows"),
            ("DELETE FROM products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO "
             "(SELECT MAX(vt) FROM products)", "FOR PORTION OF bounds cannot read rows"),
            ("DELETE FROM products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO TIMESTAMP '2024-01-01 00:00:00'",
             "FOR PORTION OF bounds have the period's type"),
            ("DELETE FROM products FOR PORTION OF valid_at FROM 1 TO 2", "FOR PORTION OF bounds have the period's type"),
            ("DELETE FROM products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO COUNT(*)", "aggregate"),
            ("DELETE FROM products FOR PORTION OF nothing FROM DATE '2023-09-01' TO DATE '2024-01-01'",
             "unknown period"),
            ("UPDATE products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO DATE '2024-01-01' SET vf = vt",
             "FOR PORTION OF cannot set the period's columns"),
            ("UPDATE products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO DATE '2024-01-01' SET vt = vf",
             "FOR PORTION OF cannot set the period's columns"),
            ("UPDATE products FOR PORTION OF valid_at FROM DATE '2023-09-01' SET price = 1", "expected SQL keyword"),
            ("UPDATE products FOR PORTION OF valid_at FROM DATE '2023-09-01' DATE '2023-10-01' SET price = 1",
             "expected SQL keyword"),
            ("UPDATE products FOR valid_at FROM DATE '2023-09-01' TO DATE '2024-01-01' SET price = 1",
             "expected SQL keyword"),
            ("UPDATE products FOR PORTION valid_at FROM DATE '2023-09-01' TO DATE '2024-01-01' SET price = 1",
             "expected SQL keyword")]:
        case(sql, error)
    case("SELECT COUNT(*) FROM products", [(4,)])
    case("UPDATE products FOR PORTION OF valid_at FROM DATE '2030-01-01' TO DATE '2030-02-01' SET price = 1 "
         "WHERE product_no = 7", [])
    case("UPDATE products FOR PORTION OF valid_at FROM DATE '2000-01-01' TO DATE '2020-01-01' SET price = 1", [])
    case("SELECT COUNT(*) FROM products WHERE price = 1", [(0,)])
    # A DATE bound of a TIMESTAMP period is its midnight; a finer timestamp is rounded to the column.
    case("CREATE TABLE shifts (who INTEGER, a TIMESTAMP(0), z TIMESTAMP(0), PERIOD FOR w (a, z))", [])
    case("INSERT INTO shifts VALUES (1, TIMESTAMP '2020-01-01 08:00:00', TIMESTAMP '2020-01-02 20:00:00')", [])
    case("DELETE FROM shifts FOR PORTION OF w FROM TIMESTAMP '2020-01-01 12:00:00' TO DATE '2020-01-02'", [])
    case("SELECT who, a, z FROM shifts ORDER BY a",
         [(1, "2020-01-01 08:00:00", "2020-01-01 12:00:00"), (1, "2020-01-02 00:00:00", "2020-01-02 20:00:00")])
    case("UPDATE shifts FOR PORTION OF w FROM TIMESTAMP '2020-01-02 10:00:00.4' TO TIMESTAMP '2020-01-02 11:00:00' "
         "SET who = 2", [])
    case("SELECT who, a, z FROM shifts ORDER BY a",
         [(1, "2020-01-01 08:00:00", "2020-01-01 12:00:00"), (1, "2020-01-02 00:00:00", "2020-01-02 10:00:00"),
          (2, "2020-01-02 10:00:00", "2020-01-02 11:00:00"), (1, "2020-01-02 11:00:00", "2020-01-02 20:00:00")])
    # In autocommit the change and its leftovers are committed: columns can change next.
    case("ALTER TABLE shifts ADD COLUMN note TEXT", [])
    # Leftovers are inserted rows: BEFORE INSERT triggers, generated columns, CHECK, then AFTER triggers.
    case("CREATE TABLE r (k INTEGER, v INTEGER, s DATE, f DATE, days INTEGER GENERATED ALWAYS AS (f - s), "
         "PERIOD FOR p (s, f), CONSTRAINT positive CHECK (v >= 0))", [])
    case("CREATE TABLE log (what TEXT, v INTEGER, s DATE, f DATE)", [])
    case("CREATE TRIGGER bi BEFORE INSERT ON r FOR EACH ROW SET NEW.v = NEW.v + 100", [])
    case("CREATE TRIGGER ai AFTER INSERT ON r FOR EACH ROW INSERT INTO log VALUES ('ai', NEW.v, NEW.s, NEW.f)", [])
    case("CREATE TRIGGER au AFTER UPDATE ON r FOR EACH ROW INSERT INTO log VALUES ('au', NEW.v, NEW.s, NEW.f)", [])
    case("CREATE TRIGGER ad AFTER DELETE ON r FOR EACH ROW INSERT INTO log VALUES ('ad', OLD.v, OLD.s, OLD.f)", [])
    case("CREATE TRIGGER si AFTER INSERT ON r FOR EACH STATEMENT INSERT INTO log VALUES ('si', NULL, NULL, NULL)", [])
    case("CREATE TRIGGER su AFTER UPDATE OF s ON r FOR EACH STATEMENT "
         "INSERT INTO log VALUES ('su', NULL, NULL, NULL)", [])
    case("CREATE TRIGGER ru AFTER UPDATE OF f ON r FOR EACH ROW "
         "INSERT INTO log VALUES ('ru', NEW.v, NEW.s, NEW.f)", [])
    case("CREATE TRIGGER sf AFTER UPDATE OF f ON r FOR EACH STATEMENT "
         "INSERT INTO log VALUES ('sf', NULL, NULL, NULL)", [])
    case("INSERT INTO r (k, v, s, f) VALUES (1, 0, DATE '2020-01-01', DATE '2020-01-31')", [])
    case("DELETE FROM log", [])
    case("UPDATE r FOR PORTION OF p FROM DATE '2020-01-10' TO DATE '2020-01-20' SET v = 7", [])
    case("SELECT v, s, f, days FROM r ORDER BY s",
         [(200, "2020-01-01", "2020-01-10", 9), (7, "2020-01-10", "2020-01-20", 10),
          (200, "2020-01-20", "2020-01-31", 11)])
    case("SELECT what, v, s, f FROM log ORDER BY what, s",
         [("ai", 200, "2020-01-01", "2020-01-10"), ("ai", 200, "2020-01-20", "2020-01-31"),
          ("au", 7, "2020-01-10", "2020-01-20"), ("ru", 7, "2020-01-10", "2020-01-20"), ("sf", None, None, None),
          ("si", None, None, None), ("su", None, None, None)])
    case("DELETE FROM log", [])
    case("DELETE FROM r FOR PORTION OF p FROM DATE '2020-01-15' TO DATE '2020-01-25'", [])
    case("SELECT v, s, f, days FROM r ORDER BY s",
         [(200, "2020-01-01", "2020-01-10", 9), (107, "2020-01-10", "2020-01-15", 5),
          (300, "2020-01-25", "2020-01-31", 6)])
    case("SELECT what, v, s, f FROM log ORDER BY what, s",
         [("ad", 7, "2020-01-10", "2020-01-20"), ("ad", 200, "2020-01-20", "2020-01-31"),
          ("ai", 107, "2020-01-10", "2020-01-15"), ("ai", 300, "2020-01-25", "2020-01-31"),
          ("si", None, None, None)])
    case("DELETE FROM log", [])
    # No leftovers: the statement triggers still fire, the row triggers do not.
    case("DELETE FROM r FOR PORTION OF p FROM DATE '2020-01-25' TO DATE '2020-02-25'", [])
    case("SELECT what, v FROM log ORDER BY what", [("ad", 300), ("si", None)])
    case("DROP TRIGGER bi", [])
    case("DROP TRIGGER ru", [])
    case("DROP TRIGGER sf", [])
    case("UPDATE r FOR PORTION OF p FROM DATE '2020-01-02' TO DATE '2020-01-03' SET v = -1",
         'violates check constraint "positive"')
    case("CREATE TRIGGER neg BEFORE INSERT ON r FOR EACH ROW WHEN (NEW.f < DATE '2020-01-05') SET NEW.v = -1", [])
    case("UPDATE r FOR PORTION OF p FROM DATE '2020-01-03' TO DATE '2020-01-04' SET v = 5",
         'violates check constraint "positive"')
    case("DELETE FROM r FOR PORTION OF p FROM DATE '2020-01-03' TO DATE '2020-01-04'",
         'violates check constraint "positive"')
    case("CREATE TRIGGER stop BEFORE INSERT ON r FOR EACH ROW WHEN (NEW.f = DATE '2020-01-11') "
         "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'no leftover here'", [])
    case("UPDATE r FOR PORTION OF p FROM DATE '2020-01-11' TO DATE '2020-01-12' SET v = 5", "no leftover here")
    case("SELECT v, s, f FROM r ORDER BY s",
         [(200, "2020-01-01", "2020-01-10"), (107, "2020-01-10", "2020-01-15")])
    case("DROP TRIGGER neg", [])
    case("DROP TRIGGER stop", [])
    # RETURNING and delta tables give the changed rows, never the leftovers;
    # the count leaves them out too.
    case("UPDATE r FOR PORTION OF p FROM DATE '2020-01-03' TO DATE '2020-01-04' SET v = 1 RETURNING v, s, f, days",
         [(1, "2020-01-03", "2020-01-04", 1)])
    case("SELECT v, s, f FROM OLD TABLE (DELETE FROM r FOR PORTION OF p FROM DATE '2020-01-02' "
         "TO DATE '2020-01-03') AS o", [(200, "2020-01-01", "2020-01-03")])
    case("SELECT v, s, f FROM NEW TABLE (UPDATE r FOR PORTION OF p FROM DATE '2020-01-12' "
         "TO DATE '2020-01-13' SET v = 3) AS o", [(3, "2020-01-12", "2020-01-13")])
    case("SELECT o.v, o.f - o.s FROM FINAL TABLE (UPDATE r FOR PORTION OF p FROM DATE '2020-01-11' "
         "TO DATE '2020-01-12' SET v = 4) AS o", [(4, 1)])
    case("SELECT v, s, f FROM r ORDER BY s",
         [(200, "2020-01-01", "2020-01-02"), (1, "2020-01-03", "2020-01-04"), (200, "2020-01-04", "2020-01-10"),
          (107, "2020-01-10", "2020-01-11"), (4, "2020-01-11", "2020-01-12"), (3, "2020-01-12", "2020-01-13"),
          (107, "2020-01-13", "2020-01-15")])
    got = changing(e, "UPDATE r FOR PORTION OF p FROM DATE '2020-01-01' TO DATE '2020-01-14' SET v = 9")
    assert got == ([], 7), got
    got = changing(e, "DELETE FROM r FOR PORTION OF p FROM DATE '2020-01-05' TO DATE '2020-01-06'")
    assert got == ([], 1), got
    case("SELECT COUNT(*), SUM(f - s) FROM r", [(9, 12)])
    # Keys: leftovers copy every column, so a key without the period refuses them.
    case("CREATE TABLE ip (id INTEGER PRIMARY KEY, s DATE, f DATE, PERIOD FOR p (s, f))", [])
    case("INSERT INTO ip VALUES (1, DATE '2020-01-01', DATE '2020-03-01')", [])
    case("DELETE FROM ip FOR PORTION OF p FROM DATE '2020-02-01' TO DATE '2020-02-15'",
         "duplicate key value violates unique constraint")
    case("DELETE FROM ip FOR PORTION OF p FROM DATE '2019-01-01' TO DATE '2020-02-15'", [])
    case("SELECT id, s, f FROM ip", [(1, "2020-02-15", "2020-03-01")])
    case("CREATE TABLE u (k INTEGER UNIQUE, s DATE, f DATE, PERIOD FOR p (s, f))", [])
    case("INSERT INTO u VALUES (1, DATE '2020-01-01', DATE '2020-03-01')", [])
    case("UPDATE u FOR PORTION OF p FROM DATE '2020-02-01' TO DATE '2020-02-15' SET k = 2", "duplicate key")
    case("UPDATE u FOR PORTION OF p FROM DATE '2020-01-01' TO DATE '2020-03-01' SET k = 2", [])
    case("SELECT k, s, f FROM u", [(2, "2020-01-01", "2020-03-01")])
    # Foreign keys: the leftovers keep the old reference, the changed rows need theirs.
    case("CREATE TABLE parent (id INTEGER PRIMARY KEY)", [])
    case("INSERT INTO parent VALUES (1), (2)", [])
    case("CREATE TABLE child (pid INTEGER REFERENCES parent (id) ON DELETE CASCADE, s DATE, f DATE, "
         "PERIOD FOR p (s, f))", [])
    case("INSERT INTO child VALUES (1, DATE '2020-01-01', DATE '2020-03-01')", [])
    case("UPDATE child FOR PORTION OF p FROM DATE '2020-02-01' TO DATE '2020-02-15' SET pid = 2", [])
    case("UPDATE child FOR PORTION OF p FROM DATE '2020-01-05' TO DATE '2020-01-06' SET pid = 3", "foreign key")
    case("SELECT pid, s, f FROM child ORDER BY s",
         [(1, "2020-01-01", "2020-02-01"), (2, "2020-02-01", "2020-02-15"), (1, "2020-02-15", "2020-03-01")])
    case("DELETE FROM parent WHERE id = 2", [])
    case("SELECT pid, s, f FROM child ORDER BY s",
         [(1, "2020-01-01", "2020-02-01"), (1, "2020-02-15", "2020-03-01")])
    # The leftovers keep a referenced key: NO ACTION sees it after the
    # statement, CASCADE acts on the row deleted.
    case("CREATE TABLE pp (id INTEGER UNIQUE, s DATE, f DATE, PERIOD FOR p (s, f))", [])
    case("INSERT INTO pp VALUES (1, DATE '2020-01-01', DATE '2020-03-01'), (2, DATE '2020-01-01', DATE '2020-03-01')",
         [])
    case("CREATE TABLE kept (pid INTEGER REFERENCES pp (id))", [])
    case("CREATE TABLE gone (pid INTEGER REFERENCES pp (id) ON DELETE CASCADE)", [])
    case("INSERT INTO kept VALUES (1)", [])
    case("INSERT INTO gone VALUES (2), (2)", [])
    case("DELETE FROM pp FOR PORTION OF p FROM DATE '2020-02-01' TO DATE '2020-04-01' WHERE id = 1", [])
    case("DELETE FROM pp FOR PORTION OF p FROM DATE '2020-02-01' TO DATE '2020-04-01' WHERE id = 2", [])
    case("SELECT id, s, f FROM pp ORDER BY id", [(1, "2020-01-01", "2020-02-01"), (2, "2020-01-01", "2020-02-01")])
    case("SELECT (SELECT COUNT(*) FROM kept), (SELECT COUNT(*) FROM gone)", [(1, 0)])
    case("UPDATE pp FOR PORTION OF p FROM DATE '2020-01-10' TO DATE '2020-04-01' SET id = 3 WHERE id = 1", [])
    case("DELETE FROM pp FOR PORTION OF p FROM DATE '2020-01-01' TO DATE '2020-01-10' WHERE id = 1", "foreign key")
    case("SELECT id, s, f FROM pp ORDER BY id", [(1, "2020-01-01", "2020-01-10"), (2, "2020-01-01", "2020-02-01"),
                                                 (3, "2020-01-10", "2020-02-01")])
    # Rollback removes the leftovers with the change.
    case("BEGIN", [])
    case("UPDATE child FOR PORTION OF p FROM DATE '2020-01-10' TO DATE '2020-01-11' SET pid = 1", [])
    case("SELECT COUNT(*) FROM child", [(4,)])
    case("ROLLBACK", [])
    case("SELECT COUNT(*) FROM child", [(2,)])
    case("BEGIN", [])
    case("SAVEPOINT a", [])
    case("DELETE FROM child FOR PORTION OF p FROM DATE '2020-01-10' TO DATE '2020-01-11'", [])
    case("ROLLBACK TO SAVEPOINT a", [])
    case("DELETE FROM child FOR PORTION OF p FROM DATE '2020-01-20' TO DATE '2020-01-21'", [])
    case("COMMIT", [])
    case("SELECT pid, s, f FROM child ORDER BY s",
         [(1, "2020-01-01", "2020-01-20"), (1, "2020-01-21", "2020-02-01"), (1, "2020-02-15", "2020-03-01")])
    # Views have no periods.
    case("CREATE VIEW cv AS SELECT pid, s, f FROM child WHERE pid = 1", [])
    case("UPDATE cv FOR PORTION OF p FROM DATE '2020-01-10' TO DATE '2020-01-11' SET pid = 2",
         "FOR PORTION OF needs a table, not a view")
    case("DELETE FROM cv FOR PORTION OF p FROM DATE '2020-01-10' TO DATE '2020-01-11'",
         "FOR PORTION OF needs a table, not a view")
    # Correlation names hide the table's name, in subqueries and views too.
    case("CREATE TABLE base (a INTEGER, b INTEGER)", [])
    case("INSERT INTO base VALUES (1, 10), (2, 20), (3, 30)", [])
    case("CREATE TABLE other (a INTEGER)", [])
    case("INSERT INTO other VALUES (1), (3)", [])
    case("UPDATE base AS t SET b = b + 1 WHERE EXISTS (SELECT 1 FROM other WHERE other.a = t.a) RETURNING t.a, t.b",
         [(1, 11), (3, 31)])
    case("UPDATE base t SET b = (SELECT COUNT(*) FROM other WHERE other.a <= t.a) WHERE t.a > 1", [])
    case("SELECT a, b FROM base ORDER BY a", [(1, 11), (2, 1), (3, 2)])
    case("UPDATE base AS t SET b = 0 WHERE base.a = 1", "unknown column")
    case("UPDATE base AS t SET base.b = 0", "SET target")
    case("DELETE FROM base AS t WHERE t.a IN (SELECT a FROM other) RETURNING t.a, t.b", [(1, 11), (3, 2)])
    case("DELETE FROM base t", [])
    case("SELECT COUNT(*) FROM base", [(0,)])
    case("INSERT INTO base VALUES (1, 10), (2, 20)", [])
    case("CREATE VIEW bv AS SELECT a, b FROM base WHERE a > 0", [])
    case("UPDATE bv AS x SET b = x.b + 5 WHERE x.a = 1", [])
    case("UPDATE bv AS x SET b = 0 WHERE bv.a = 1", "unknown column")
    case("DELETE FROM bv y WHERE y.b = 20 RETURNING y.a", [(2,)])
    case("CREATE VIEW bq AS SELECT base.a, base.b FROM base WHERE base.a > 0", [])
    case("CREATE VIEW ren AS SELECT a AS id, b FROM base", [])
    case("UPDATE ren AS x SET b = 0 WHERE EXISTS (SELECT 1 FROM other WHERE other.a = x.a)", "unknown column")
    case("UPDATE bq AS x SET b = x.b + 1 WHERE x.a = 1 RETURNING x.b", [(16,)])
    case("DELETE FROM bq AS x WHERE x.a = 7", [])
    case("CREATE VIEW jv AS SELECT a, b, a + b AS c FROM base", [])
    case("CREATE TRIGGER jvu INSTEAD OF UPDATE ON jv FOR EACH ROW UPDATE base SET b = NEW.b WHERE a = OLD.a", [])
    case("CREATE TRIGGER jvd INSTEAD OF DELETE ON jv FOR EACH ROW DELETE FROM base WHERE a = OLD.a", [])
    case("UPDATE jv AS x SET b = 99 WHERE x.c = 17", [])
    case("UPDATE jv AS x SET b = 98 WHERE jv.a = 1", "unknown column")
    case("SELECT a, b FROM base", [(1, 99)])
    case("DELETE FROM jv x WHERE x.a = 1", [])
    case("SELECT COUNT(*) FROM base", [(0,)])
    return count[0]


def prepared(library):
    """Bounds as parameters are read at each execution."""
    e = Engine(library)
    lib = e.lib
    setup(lib)
    expect(e, "CREATE TABLE t (k INTEGER, s DATE, f DATE, PERIOD FOR p (s, f))", [])
    expect(e, "INSERT INTO t VALUES (1, DATE '2020-01-01', DATE '2020-12-31')", [])
    s = C.c_void_p()
    sql = b"UPDATE t FOR PORTION OF p FROM ? TO ? SET k = ? WHERE k = 1"
    assert lib.db_prepare(e.db, sql, C.byref(s)) == 0, e.error()

    def run(a, b, k):
        for n, v in enumerate((a, b)):
            if v is None:
                assert lib.db_bind_null(s, n + 1) == 0
            elif isinstance(v, int):
                assert lib.db_bind_integer(s, n + 1, v) == 0
            else:
                assert lib.db_bind_date(s, n + 1, v.encode()) == 0, e.error()
        assert lib.db_bind_integer(s, 3, k) == 0
        status = lib.db_execute(s)
        result = lib.db_changes(s) if status == 0 else ("error", status, e.error()[1])
        lib.db_reset(s)
        return result

    assert run("2020-03-01", "2020-04-01", 2) == 1
    # A NULL bound is refused, whatever the bounds were before.
    assert run(None, "2020-06-01", 4)[1] == -6
    assert run("2020-06-01", "2020-07-01", 3) == 1
    assert run("2020-06-01", None, 4)[1] == -6
    assert run("2020-07-01", "2020-06-01", 4)[1] == -6
    assert run(5, 6, 4)[1] == -5
    assert run("2021-01-01", "2021-02-01", 4) == 0
    expect(e, "SELECT k, s, f FROM t ORDER BY s",
           [(1, "2020-01-01", "2020-03-01"), (2, "2020-03-01", "2020-04-01"), (1, "2020-04-01", "2020-06-01"),
            (3, "2020-06-01", "2020-07-01"), (1, "2020-07-01", "2020-12-31")])
    lib.db_finalize(s)
    return 7


def live(library):
    """Leftovers are logged with the change and survive a checkpoint and
    reopening."""
    e = Engine(library)
    lib = e.lib
    lib.db_open_live.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_live.restype = C.c_int
    assert lib.db_close(e.db) == 0
    e.db = None
    path = tempfile.mkdtemp(prefix="dsadb-portions-")
    try:
        def reopen():
            if e.db:
                assert lib.db_close(e.db) == 0
            e.db = C.c_void_p()
            assert lib.db_open_live(None, path.encode(), C.byref(e.db)) == 0
        reopen()
        expect(e, "CREATE TABLE t (k INTEGER, v INTEGER, s DATE, f DATE, PERIOD FOR p (s, f), "
                  "PRIMARY KEY (k, p WITHOUT OVERLAPS))", [])
        expect(e, "INSERT INTO t VALUES (1, 0, DATE '2020-01-01', DATE '2020-12-31')", [])
        expected = [(1, 0, "2020-01-01", "2020-12-31")]
        for step in range(3):
            a, b = 10 + 20 * step, 15 + 20 * step
            expect(e, "UPDATE t FOR PORTION OF p FROM %s TO %s SET v = %d" % (lit(a), lit(b), step + 1), [])
            expect(e, "DELETE FROM t FOR PORTION OF p FROM %s TO %s" % (lit(b + 1), lit(b + 2)), [])
            reopen()
            got = e.run("SELECT k, v, s, f FROM t ORDER BY s")
            assert len(got) == 3 * step + 4, got
            assert sum(1 for r in got if r[1] == step + 1) == 1, got
            if step == 1:
                expect(e, "CHECKPOINT", [])
            expected = got
        reopen()
        expect(e, "SELECT k, v, s, f FROM t ORDER BY s", expected)
        expect(e, "INSERT INTO t VALUES (1, 9, DATE '2020-01-11', DATE '2020-01-12')", "overlapping periods")
        assert lib.db_close(e.db) == 0
        e.db = None
    finally:
        shutil.rmtree(path)
    return 3


def main():
    library = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "../build/libdsadb.so")
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 3000
    totals = {}
    for seed, keyed in ((1, True), (2, False), (3, True)):
        for name, n in random_rounds(library, rounds // 3, seed, keyed).items():
            totals[name] = totals.get(name, 0) + n
    count = fixed(library) + prepared(library) + live(library)
    print("FOR PORTION OF: %(update)d updates, %(delete)d deletes, %(leftovers)d leftovers, %(insert)d inserts, "
          "%(aliased)d aliased changes, %(refused)d refused" % totals + "; %d fixed cases" % count)


if __name__ == "__main__":
    main()
