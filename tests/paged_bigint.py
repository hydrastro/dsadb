"""Paged writes on BIGINT keys (paged_bigint_keys), against a resident copy.

With paged_bigint_keys on (the default) a table keyed by BIGINT is
indexed with 64-bit keys, whatever they are, so the paged writer writes
it: random inserts, updates that move keys across the whole range,
deletes, upserts and ordered reads both ways, with savepoints, rollback,
checkpoints and reopening, give the rows the same statements give a
resident copy, with keys from -2^63 to 2^63 - 1 and runs of consecutive
keys past 2^40. The older layouts still read and write as they did:
with fit, a table whose keys fit in 32 bits is indexed (v3, v4 with
postings), a key past 32 bits is refused (22003) and changes nothing,
and a table with one is read and written by a resident writer only;
with off, the table is not indexed. Compaction and index rebuilds with
the default bring every such table to 64-bit keys.
"""
from pathlib import Path
import importlib.util
import random
import sys
import tempfile

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)

LOW, HIGH = -2147483648, 2147483647
MIN64, MAX64 = -2 ** 63, 2 ** 63 - 1
CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def status_of(db, sql, args=()):
    try:
        db.execute(sql, args)
    except dsadb.Error as e:
        return e.status
    raise AssertionError(sql)


ALL = "SELECT k, v, w FROM t ORDER BY k"


def seed(path, keys, extra=(), settings=()):
    with dsadb.connect(live=str(path)) as db:
        for sql in settings:
            db.execute(sql)
        db.execute("CREATE TABLE t(k BIGINT PRIMARY KEY, v TEXT, w INT)")
        db.executemany("INSERT INTO t VALUES(?,?,?)", [(k, "v%d" % k, k % 7) for k in keys])
        for sql in extra:
            db.execute(sql)
        db.vacuum_indexed()


def history(root, secondary):
    """Random paged writes against a resident shadow."""
    path, shadow = root / ("history2" if secondary else "history"), root / ("shadow2" if secondary else "shadow")
    rng = random.Random(77 + secondary)
    keys = sorted(set([LOW, HIGH, 0, -1, 1, LOW - 1, HIGH + 1, MIN64, MAX64, 2 ** 53 + 1, -(2 ** 53) - 1] +
                      [rng.randint(LOW, HIGH) for _ in range(200)] + [rng.randint(MIN64, MAX64) for _ in range(200)] +
                      list(range(2 ** 40 - 300, 2 ** 40 + 300)) + list(range(2 ** 32 - 150, 2 ** 32 + 150))))
    extra = ["CREATE INDEX t_w ON t(w)"] if secondary else []
    for p in (path, shadow):
        with dsadb.connect(live=str(p)) as db:
            if secondary:
                db.execute("SET paged_secondary = on")
            db.execute("CREATE TABLE t(k BIGINT PRIMARY KEY, v TEXT, w INT)")
            db.executemany("INSERT INTO t VALUES(?,?,?)", [(k, "v%d" % k, k % 7) for k in keys])
            for sql in extra:
                db.execute(sql)
            db.vacuum_indexed()
    pool = keys + [rng.randint(LOW, HIGH) for _ in range(100)] + [rng.randint(MIN64, MAX64) for _ in range(100)]
    for epoch in range(6):
        with dsadb.connect(live=str(path), paged_write=True) as db, dsadb.connect(live=str(shadow)) as ref:
            if secondary:
                db.execute("SET paged_secondary = on")
            check(db.execute(ALL), ref.execute(ALL), "epoch start")
            explicit = epoch % 2 == 0
            if explicit:
                for c in (db, ref):
                    c.execute("BEGIN")
            for j in range(120):
                if explicit and j == 40:
                    for c in (db, ref):
                        c.execute("SAVEPOINT s")
                if explicit and j == 80:
                    for c in (db, ref):
                        c.execute("ROLLBACK TO s")
                k, k2 = rng.choice(pool), rng.choice(pool)
                op = rng.randrange(8)
                if op == 0:
                    sql, args = "INSERT INTO t VALUES(?,?,?) ON CONFLICT(k) DO NOTHING", (k, "i%d" % j, j % 5)
                elif op == 1:
                    sql, args = ("INSERT INTO t VALUES(?,?,?) ON CONFLICT(k) DO UPDATE SET v = excluded.v",
                                 (k, "u%d" % j, j % 3))
                elif op == 2:
                    sql, args = "UPDATE t SET v = ?, w = w + 1 WHERE k = ?", ("c%d" % j, k)
                elif op == 3:
                    sql, args = "UPDATE t SET k = ? WHERE k = ?", (k2, k)
                elif op == 4:
                    sql, args = "DELETE FROM t WHERE k = ?", (k,)
                elif op == 5:
                    lo, hi = sorted((k, k2))
                    sql, args = rng.choice([
                        ("SELECT k, v FROM t WHERE k BETWEEN ? AND ? ORDER BY k LIMIT 20", (lo, hi)),
                        ("SELECT k, v FROM t WHERE k <= ? ORDER BY k DESC LIMIT 7", (k,)),
                        ("SELECT k FROM t WHERE k > ? ORDER BY k LIMIT 7", (k,)),
                        ("SELECT COUNT(*), MIN(k), MAX(k) FROM t", ())])
                elif op == 6:
                    sql, args = "SELECT COUNT(*), MIN(k), MAX(k) FROM t WHERE w = ?", (k % 7,)
                else:
                    sql, args = "INSERT INTO t VALUES(?,?,?)", (k, "x", 1)
                results = []
                for c in (db, ref):
                    try:
                        results.append(("ok", c.execute(sql, args)))
                    except dsadb.Error as e:
                        results.append(("error", e.status))
                check(results[0], results[1], (sql, args))
                if op <= 4 and results[0][0] == "ok":
                    check(db.changes, ref.changes, ("changes", sql, args))
            if explicit:
                commit = epoch != 2
                for c in (db, ref):
                    c.execute("COMMIT" if commit else "ROLLBACK")
            check(db.execute(ALL), ref.execute(ALL), "epoch end")
            db.execute("CHECKPOINT")
            db.integrity_check()
    with dsadb.connect(live=str(path), reader=True) as db, dsadb.connect(live=str(shadow)) as ref:
        check(db.execute(ALL), ref.execute(ALL), "a reader after reopening")
        check(db.execute("SELECT v FROM t WHERE k = ?", (keys[3],)),
              ref.execute("SELECT v FROM t WHERE k = ?", (keys[3],)), "a point read")


def far(root):
    """Keys anywhere in 64 bits, written paged, read back after reopening."""
    path = root / "far"
    seed(path, [LOW, -5, 0, 5, HIGH])
    with dsadb.connect(live=str(path), paged_write=True) as db:
        for sql, args in [("INSERT INTO t VALUES(?, 'x', 0)", (HIGH + 1,)),
                          ("INSERT INTO t VALUES(?, 'x', 0)", (LOW - 1,)),
                          ("UPDATE t SET k = ? WHERE k = 5", (2 ** 40,)),
                          ("INSERT INTO t VALUES(?, 'x', 0) ON CONFLICT(k) DO NOTHING", (2 ** 33,)),
                          ("INSERT INTO t VALUES(?, 'x', 0) ON CONFLICT(k) DO UPDATE SET v = 'y'", (-2 ** 35,)),
                          ("INSERT INTO t VALUES(?, 'min', 0)", (MIN64,)),
                          ("INSERT INTO t VALUES(?, 'max', 0)", (MAX64,))]:
            db.execute(sql, args)
        db.execute("INSERT INTO t SELECT value + ?, 'run', 1 FROM generate_series(1, 5000)", (2 ** 53,))
        want = sorted([LOW - 1, LOW, -2 ** 35, -5, 0, HIGH, HIGH + 1, 2 ** 33, 2 ** 40, MIN64, MAX64] +
                      [2 ** 53 + i for i in range(1, 5001)])
        check([r[0] for r in db.execute("SELECT k FROM t ORDER BY k")], want, "every key in order")
        check(db.execute("SELECT v FROM t WHERE k = ?", (MAX64,)), [("max",)], "the largest key")
        check(db.execute("SELECT k FROM t WHERE k < ? ORDER BY k DESC LIMIT 2", (2 ** 53,)),
              [(2 ** 40,), (2 ** 33,)], "down from a far key")
        db.integrity_check()
    with dsadb.connect(live=str(path), reader=True) as db:
        check(db.execute("SELECT COUNT(*), MIN(k), MAX(k) FROM t"), [(len(want), MIN64, MAX64)], "reopened")
        check(db.execute("SELECT COUNT(*) FROM t WHERE k BETWEEN ? AND ?", (2 ** 53 + 100, 2 ** 53 + 199)), [(100,)],
              "a far range")
    dsadb.compact_paged(str(path))
    with dsadb.connect(live=str(path), paged_write=True) as db:
        check([r[0] for r in db.execute("SELECT k FROM t ORDER BY k")], want, "compacted")
        db.execute("DELETE FROM t WHERE k > ?", (2 ** 53 + 2500,))
        check(db.execute("SELECT MAX(k) FROM t"), [(2 ** 53 + 2500,)], "a paged delete after compaction")
        db.integrity_check()


def bounds(root):
    """With fit: keys past 32 bits refused paged, a table holding one
    unindexed."""
    path = root / "bounds"
    seed(path, [LOW, -5, 0, 5, HIGH], settings=("SET paged_bigint_keys = fit",))
    with dsadb.connect(live=str(path), paged_write=True) as db:
        before = db.execute(ALL)
        for sql, args in [("INSERT INTO t VALUES(?, 'x', 0)", (HIGH + 1,)),
                          ("INSERT INTO t VALUES(?, 'x', 0)", (LOW - 1,)),
                          ("UPDATE t SET k = ? WHERE k = 5", (2 ** 40,)),
                          ("INSERT INTO t VALUES(?, 'x', 0) ON CONFLICT(k) DO NOTHING", (2 ** 33,)),
                          ("INSERT INTO t VALUES(?, 'x', 0) ON CONFLICT(k) DO UPDATE SET v = 'y'", (-2 ** 35,))]:
            check(status_of(db, sql, args), "RANGE", sql)
        check(db.execute(ALL), before, "refused keys change nothing")
        db.execute("INSERT INTO t VALUES(?, 'top', 1)", (HIGH - 1,))
        check(db.execute("SELECT v FROM t WHERE k = ?", (HIGH - 1,)), [("top",)], "a key just inside")
    # A key past 32 bits: the table is read, and written by a resident
    # writer only, until it fits again.
    with dsadb.connect(live=str(path)) as db:
        db.execute("SET paged_bigint_keys = fit")
        db.execute("INSERT INTO t VALUES(?, 'far', 2)", (9007199254740993,))
        db.vacuum_indexed()
    with dsadb.connect(live=str(path), paged_write=True) as db:
        check(status_of(db, "UPDATE t SET v = 'z' WHERE k = 0"), "STATE", "an unindexed wide table")
        check(db.execute("SELECT v FROM t WHERE k = ?", (9007199254740993,)), [("far",)], "a far key read")
        check(db.execute("SELECT COUNT(*) FROM t WHERE k BETWEEN -10 AND 10"), [(3,)], "a range read")
        db.integrity_check()
    with dsadb.connect(live=str(path)) as db:
        db.execute("SET paged_bigint_keys = fit")
        db.execute("DELETE FROM t WHERE k > ?", (HIGH,))
        db.vacuum_indexed()
    with dsadb.connect(live=str(path), paged_write=True) as db:
        db.execute("UPDATE t SET v = 'paged again' WHERE k = 0")
        check(db.execute("SELECT v FROM t WHERE k = 0"), [("paged again",)], "indexed once its keys fit")
        db.integrity_check()
    # Compacted with the default: 64-bit keys, any key.
    dsadb.compact_paged(str(path))
    with dsadb.connect(live=str(path), paged_write=True) as db:
        db.execute("INSERT INTO t VALUES(?, 'wide now', 3)", (2 ** 60,))
        check(db.execute("SELECT v FROM t WHERE k = ?", (2 ** 60,)), [("wide now",)], "a far key after compaction")
        db.integrity_check()


def formats(root):
    """Built with the setting off: the old layout. Rebuilt and compacted
    with it on: indexed, also from an unindexed paged table."""
    path = root / "formats"
    with dsadb.connect(live=str(path)) as db:
        db.execute("SET paged_bigint_keys = off")
        db.execute("CREATE TABLE t(k BIGINT PRIMARY KEY, v TEXT, w INT)")
        db.execute("CREATE TABLE far(k BIGINT PRIMARY KEY)")
        db.executemany("INSERT INTO t VALUES(?,?,?)", [(k, "v%d" % k, 0) for k in range(-50, 50)])
        db.execute("INSERT INTO far VALUES(1), (?)", (2 ** 50,))
        db.vacuum_indexed()
    with dsadb.connect(live=str(path), paged_write=True) as db:
        check(status_of(db, "UPDATE t SET v = 'x' WHERE k = 1"), "STATE", "a version 1 index")
    dsadb.compact_paged(str(path))
    with dsadb.connect(live=str(path), paged_write=True) as db:
        db.execute("UPDATE t SET v = 'compacted' WHERE k = 1")
        db.execute("INSERT INTO far VALUES(3)")
        check(db.execute("SELECT k FROM far ORDER BY k"), [(1,), (3,), (2 ** 50,)], "the far table indexed")
        db.integrity_check()
    dsadb.rebuild_live_index(str(path))
    with dsadb.connect(live=str(path), paged_write=True) as db:
        check(db.execute("SELECT v FROM t WHERE k = 1"), [("compacted",)], "after a rebuild")
        db.execute("DELETE FROM t WHERE k < 0")
        check(db.execute("SELECT COUNT(*), MIN(k) FROM t"), [(50, 0)], "a paged delete after the rebuild")
        db.integrity_check()
    with dsadb.connect(live=str(path), reader=True) as db:
        check(db.execute("SELECT COUNT(*) FROM t"), [(50,)], "a reader")


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    history(root, False)
    history(root, True)
    far(root)
    bounds(root)
    formats(root)
print("paged BIGINT keys: %d checks passed" % CHECKS[0])
