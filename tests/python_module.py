#!/usr/bin/env python3
"""The dsadb Python module: types both ways, errors, statement reuse,
executemany, transactions, closing, and every way of opening a database.

Usage: python_module.py DSADB_MODULE.so DSADB_CLI
"""
import datetime
import decimal
import importlib.util
import os
import subprocess
import sys
import tempfile


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def raises(dsadb, code, fn, *args, **kwargs):
    try:
        fn(*args, **kwargs)
    except dsadb.Error as e:
        assert e.code == code, (e, e.code, code)
        assert isinstance(e.status, str) and e.status
        return str(e)
    raise AssertionError(f"expected status {code}")


def types(dsadb):
    db = dsadb.connect()
    assert db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, s TEXT, d DECIMAL(12,3), b BIGINT, "
                      "f DOUBLE PRECISION, x BOOLEAN, dt DATE, ts TIMESTAMP, tm TIME, si SMALLINT)") == []
    rows = [
        (1, "plain", decimal.Decimal("12.5"), 2**40, 0.1, True, datetime.date(2024, 2, 29),
         datetime.datetime(2024, 1, 2, 3, 4, 5, 123456), datetime.time(23, 59, 58), -7),
        (2, "héllo wörld ✓", decimal.Decimal("-0.001"), -(2**62), -1e300, False, datetime.date(1, 1, 1),
         datetime.datetime(1999, 12, 31, 23, 59, 59), datetime.time(0, 0), 32767),
        (3, "", decimal.Decimal("0"), 0, 5e-324, None, None, None, None, None),
        (4, None, None, None, None, None, None, None, None, None),
    ]
    db.executemany("INSERT INTO t VALUES (?,?,?,?,?,?,?,?,?,?)", rows)
    assert db.changes == 4
    got = db.execute("SELECT * FROM t ORDER BY id")
    assert got[0] == (1, "plain", decimal.Decimal("12.500"), 2**40, 0.1, True, "2024-02-29",
                      "2024-01-02 03:04:05.123456", "23:59:58", -7), got[0]
    assert got[1] == (2, "héllo wörld ✓", decimal.Decimal("-0.001"), -(2**62), -1e300, False,
                      "0001-01-01", "1999-12-31 23:59:59", "00:00:00", 32767), got[1]
    assert got[2] == (3, "", decimal.Decimal("0.000"), 0, 5e-324, None, None, None, None, None), got[2]
    assert got[3] == (4,) + (None,) * 9
    # INTEGER is 32-bit: wider Python ints bind as BIGINT and are refused there.
    assert db.execute("SELECT ? + 1, ?, ?", (2147483647 - 1, -2147483648, 2147483648)) == \
        [(2147483647, -2147483648, 2147483648)]
    raises(dsadb, -6, db.execute, "SELECT CAST(? AS INTEGER)", (2**31,))
    raises(dsadb, -6, db.execute, "SELECT ?", (2**70,))
    # Booleans are not integers; bytes bind as text; intervals read back as text.
    assert db.execute("SELECT ? IS TRUE, ?", (True, b"raw")) == [(True, b"raw")]
    assert db.execute("SELECT INTERVAL '1-2' YEAR TO MONTH, INTERVAL '3 04:05:06' DAY TO SECOND") == \
        [("1-2", "3 04:05:06")]
    # Invalid UTF-8 survives as surrogate escapes.
    assert db.execute("SELECT ?", (b"\xff\xfe",)) == [(b"\xff\xfe",)]
    assert db.execute("SELECT ?", (bytearray(b"\x00a"),)) == [(b"\x00a",)]
    assert db.execute("SELECT ?", (memoryview(b"xyz"),)) == [(b"xyz",)]
    try:
        db.execute("SELECT ?", (object(),))
        raise AssertionError("object bound")
    except TypeError:
        pass
    # A list binds as an array, a Counter or a set as a multiset, a dict as
    # its JSON text.
    assert db.execute("SELECT ?", ([1],)) == [([1],)]
    assert db.execute("SELECT ?", ({3, 1},)) == [([1, 3],)]
    assert db.execute("SELECT ?", (frozenset(["b"]),)) == [(["b"],)]
    assert db.execute("SELECT ?", ({"a": [1, None], "b": "x"},)) == [('{"a": [1, null], "b": "x"}',)]
    assert db.execute("SELECT JSON_VALUE(?, '$.b')", ({"b": "x"},)) == [("x",)]
    try:
        db.execute("SELECT ?", ({1: object()},))
        raise AssertionError("dict of an object bound")
    except TypeError:
        pass
    raises(dsadb, -6, db.execute, "SELECT ?", (float("nan"),))
    # DOUBLE text round-trips exactly.
    for v in (1 / 3, 2.0**-1074, 1.7976931348623157e308, -0.0):
        assert db.execute("SELECT ?", (v,))[0][0] == v
    db.close()
    return 1


def errors(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE k (id INTEGER PRIMARY KEY, v INTEGER NOT NULL CHECK (v > 0))")
    message = raises(dsadb, -4, db.execute, "SELEC 1")
    assert message
    raises(dsadb, -7, db.execute, "SELECT * FROM missing")
    raises(dsadb, -8, db.execute, "INSERT INTO k VALUES (1, 0)")
    db.execute("INSERT INTO k VALUES (1, 5)")
    raises(dsadb, -8, db.execute, "INSERT INTO k VALUES (1, 6)")
    raises(dsadb, -6, db.execute, "SELECT 1 / 0")
    # Wrong parameter counts are refused before binding.
    for params in ((), (1, 2), None):
        try:
            db.execute("SELECT ? + 1", params)
            raise AssertionError("parameter count")
        except dsadb.Error as e:
            assert "parameters" in str(e)
    try:
        db.execute("SELECT 1", 5)
        raise AssertionError("non-sequence parameters")
    except TypeError:
        pass
    # A failed statement leaves the cached statement usable.
    raises(dsadb, -6, db.execute, "SELECT 10 / ?", (0,))
    assert db.execute("SELECT 10 / ?", (2,)) == [(5,)]
    # executemany stops at the first failure; earlier rows stay.
    raises(dsadb, -8, db.executemany, "INSERT INTO k VALUES (?, ?)", [(2, 1), (3, -1), (4, 1)])
    assert db.execute("SELECT id FROM k ORDER BY id") == [(1,), (2,)]
    try:
        db.executemany("INSERT INTO k VALUES (?, ?)", 7)
        raise AssertionError("non-iterable")
    except TypeError:
        pass
    db.close()
    return 1


def statements(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE s (id INTEGER PRIMARY KEY, v INTEGER)")
    db.executemany("INSERT INTO s VALUES (?, ?)", ((i, i * i) for i in range(1, 501)))
    assert db.changes == 500
    for i in range(1, 501):
        assert db.execute("SELECT v FROM s WHERE id = ?", (i,)) == [(i * i,)]
    # More distinct statements than the cache keeps.
    for i in range(700):
        assert db.execute(f"SELECT {i} + v FROM s WHERE id = 3") == [(i + 9,)]
    assert db.execute("UPDATE s SET v = 0 WHERE id <= ?", (10,)) == []
    assert db.changes == 10
    assert db.execute("SELECT COUNT(*) FROM s WHERE v = 0") == [(10,)]
    assert len(db.execute("SELECT * FROM s")) == 500
    # Results larger than one batch.
    assert db.execute("SELECT id FROM s ORDER BY id DESC")[:3] == [(500,), (499,), (498,)]
    # A cached statement outlives a schema change: it is prepared again.
    for k in range(3):
        db.execute("DROP TABLE IF EXISTS r")
        db.execute("CREATE TABLE r (id INTEGER PRIMARY KEY%s)" % "".join(", w%d TEXT" % j for j in range(k)))
        db.executemany("INSERT INTO r (id) VALUES (?)", ((i,) for i in range(k + 1)))
        assert db.execute("SELECT * FROM r WHERE id = ?", (k,)) == [(k,) + (None,) * k]
    db.execute("CREATE VIEW sv AS SELECT id FROM s WHERE id < 3")
    assert db.execute("SELECT * FROM sv") == [(1,), (2,)]
    db.execute("CREATE OR REPLACE VIEW sv AS SELECT v FROM s WHERE id = 12")
    assert db.execute("SELECT * FROM sv") == [(144,)]
    db.execute("ALTER TABLE s ADD COLUMN extra INTEGER DEFAULT 7")
    assert db.execute("SELECT * FROM s WHERE id = ?", (12,)) == [(12, 144, 7)]
    db.close()
    return 1


def transactions(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE a (id INTEGER PRIMARY KEY)")
    assert not db.in_transaction
    db.execute("BEGIN")
    assert db.in_transaction
    db.execute("INSERT INTO a VALUES (1)")
    db.execute("ROLLBACK")
    assert not db.in_transaction and db.execute("SELECT COUNT(*) FROM a") == [(0,)]
    db.execute("START TRANSACTION")
    db.execute("INSERT INTO a VALUES (2)")
    db.execute("COMMIT")
    assert db.execute("SELECT * FROM a") == [(2,)]
    db.set_clock("2030-05-06 07:08:09")
    assert db.execute("SELECT CURRENT_TIMESTAMP, LOCALTIMESTAMP") == [("2030-05-06 07:08:09+00:00",
                                                                     "2030-05-06 07:08:09")]
    db.set_clock(None)
    raises(dsadb, -6, db.set_clock, "not a time")
    db.close()
    return 1


def closing(dsadb):
    db = dsadb.connect()
    db.execute("SELECT 1")
    db.close()
    db.close()
    for fn, args in ((db.execute, ("SELECT 1",)), (db.executemany, ("SELECT 1", [])),
                     (db.set_clock, (None,))):
        try:
            fn(*args)
            raise AssertionError("closed connection used")
        except dsadb.Error:
            pass
    try:
        db.in_transaction
        raise AssertionError("closed connection used")
    except dsadb.Error:
        pass
    with dsadb.connect() as db2:
        assert db2.execute("VALUES (1), (2)") == [(1,), (2,)]
    try:
        db2.execute("SELECT 1")
        raise AssertionError("context manager left it open")
    except dsadb.Error:
        pass
    # A dropped connection closes itself.
    for _ in range(50):
        dsadb.connect().execute("SELECT 1")
    return 1


def sources(dsadb, cli):
    with tempfile.TemporaryDirectory() as folder:
        snap = os.path.join(folder, "x.snap")
        subprocess.run([cli, "--save", snap, "-e",
                        "CREATE TABLE p (id INTEGER PRIMARY KEY, v TEXT); "
                        "INSERT INTO p SELECT value, 'v' || CAST(value AS VARCHAR(9)) FROM generate_series(1, 600)"],
                       check=True, stdout=subprocess.DEVNULL)
        paged = dsadb.connect(snapshot=snap)
        loaded = dsadb.connect(load=snap)
        for sql in ("SELECT COUNT(*), MIN(v), MAX(v) FROM p", "SELECT v FROM p WHERE id = 377"):
            assert paged.execute(sql) == loaded.execute(sql)
        raises(dsadb, -10, paged.execute, "DELETE FROM p")
        loaded.execute("DELETE FROM p WHERE id > 10")
        assert loaded.execute("SELECT COUNT(*) FROM p") == [(10,)]
        paged.close()
        loaded.close()
        live = os.path.join(folder, "live")
        with dsadb.connect(live=live, memory_limit=1 << 22) as db:
            db.execute("CREATE TABLE q (id INTEGER PRIMARY KEY)")
            db.executemany("INSERT INTO q VALUES (?)", [(i,) for i in range(5)])
        with dsadb.connect(live=live) as db:
            assert db.execute("SELECT COUNT(*) FROM q") == [(5,)]
            db.execute("INSERT INTO q VALUES (9)")
        with dsadb.connect(live=live, reader=True) as db:
            assert db.execute("SELECT MAX(id), COUNT(*) FROM q") == [(9, 6)]
            raises(dsadb, -10, db.execute, "INSERT INTO q VALUES (10)")
        raises(dsadb, -7, dsadb.connect, snapshot=os.path.join(folder, "missing.snap"))
        for bad in ({"snapshot": snap, "live": live}, {"reader": True}, {"load": snap, "snapshot": snap}):
            try:
                dsadb.connect(**bad)
                raise AssertionError(bad)
            except ValueError:
                pass
        # A budget too small for the database refuses to open it.
        raises(dsadb, -3, dsadb.connect, load=snap, memory_limit=4096)
        db = dsadb.connect(memory_limit=200000, sort_memory=0)
        db.execute("CREATE TABLE r (v INTEGER)")
        db.executemany("INSERT INTO r VALUES (?)", [(i % 17,) for i in range(300)])
        assert db.execute("SELECT v, COUNT(*) FROM r GROUP BY v ORDER BY v")[0] == (0, 18)
        db.close()
        # A statement made stale by DDL, prepared again while other cached
        # statements fill the budget, lets them go and runs.
        limit = 1 << 22
        db = dsadb.connect(memory_limit=limit)
        db.execute("CREATE TABLE big (v INTEGER, t TEXT)")
        db.executemany("INSERT INTO big VALUES (?, ?)", [(i, "x" * 150 + str(i)) for i in range(1500)])
        heavy = "SELECT 0, string_agg(t, ',') FROM big"
        used = db.memory_stats["used"]
        want = len(db.execute(heavy)[0][1])
        need = db.memory_stats["peak"] - used
        listed = ",".join(str(i) for i in range(600))
        fillers = 0
        while db.memory_stats["used"] + need < limit and fillers < 250:
            db.execute("SELECT v FROM big WHERE v IN (%s) AND v > %d" % (listed, fillers))
            fillers += 1
        assert fillers > 2, fillers
        db.execute("CREATE INDEX big_v ON big (v)")
        assert len(db.execute(heavy)[0][1]) == want
        db.close()
    return 1


def additions(dsadb):
    """0.89.0: save(), timeout and integrity_check()."""
    with tempfile.TemporaryDirectory() as folder:
        snap = os.path.join(folder, "saved.snap")
        db = dsadb.connect()
        db.execute("CREATE TABLE s (id INTEGER PRIMARY KEY, v TEXT)")
        db.executemany("INSERT INTO s VALUES (?, ?)", [(i, "v%d" % i) for i in range(1000)])
        db.execute("SELECT * FROM s WHERE id = ?", (3,))
        db.save(snap)
        db.integrity_check()
        # Statements prepared before save() still run.
        assert db.execute("SELECT * FROM s WHERE id = ?", (4,)) == [(4, "v4")]
        for opened in (dsadb.connect(snapshot=snap), dsadb.connect(load=snap)):
            assert opened.execute("SELECT COUNT(*), MAX(v) FROM s") == [(1000, "v999")]
            opened.integrity_check()
            opened.close()
        error = raises(dsadb, -12, db.save, os.path.join(folder, "missing", "x.snap"))
        assert error
        try:
            db.save(os.path.join(folder, "missing", "x.snap"))
        except dsadb.Error as e:
            assert e.sqlstate == "58030", e.sqlstate
        db.close()
        raises(dsadb, -10, db.save, snap)
        raises(dsadb, -10, db.integrity_check)
    # A statement over its timeout is cancelled: CANCELLED, SQLSTATE 57014.
    db = dsadb.connect(timeout=0.05, memory_limit=1 << 26)
    assert db.timeout == 0.05
    db.execute("CREATE TABLE t (a INTEGER)")
    db.executemany("INSERT INTO t VALUES (?)", [(i,) for i in range(2000)])
    try:
        db.execute("SELECT COUNT(*) FROM t x, t y, t z WHERE x.a + y.a = z.a")
        raise AssertionError("no timeout")
    except dsadb.Error as e:
        assert e.code == -11 and e.status == "CANCELLED" and e.sqlstate == "57014", (e, e.sqlstate)
        assert "timed out" in str(e)
    # The connection stays usable; the limit applies per statement.
    assert db.execute("SELECT COUNT(*) FROM t") == [(2000,)]
    db.executemany("INSERT INTO t VALUES (?)", [(i,) for i in range(5)])
    db.timeout = None
    assert db.timeout is None
    assert db.execute("SELECT COUNT(*) FROM t x, t y WHERE x.a = y.a + 1999") == [(2,)]
    db.timeout = 2
    assert db.timeout == 2.0
    for bad in (-1, float("nan"), "x"):
        try:
            db.timeout = bad
            raise AssertionError(bad)
        except (ValueError, TypeError):
            pass
    try:
        del db.timeout
        raise AssertionError("deleted")
    except AttributeError:
        pass
    # A timeout inside a transaction fails the statement, not the transaction.
    db.timeout = 0.02
    db.execute("BEGIN")
    db.execute("INSERT INTO t VALUES (-1)")
    raises(dsadb, -11, db.execute, "SELECT COUNT(*) FROM t x, t y, t z WHERE x.a + y.a = z.a")
    db.execute("COMMIT")
    db.timeout = None
    assert db.execute("SELECT COUNT(*) FROM t WHERE a = -1") == [(1,)]
    db.close()
    try:
        dsadb.connect(timeout=-3)
        raise AssertionError("negative timeout")
    except ValueError:
        pass
    return 1


def main():
    dsadb = load(sys.argv[1])
    assert dsadb.version and issubclass(dsadb.Error, Exception)
    total = 0
    for check in (types, errors, statements, transactions, closing, additions):
        total += check(dsadb)
    total += sources(dsadb, sys.argv[2])
    print(f"dsadb Python module checks passed: {total} groups")


if __name__ == "__main__":
    main()
