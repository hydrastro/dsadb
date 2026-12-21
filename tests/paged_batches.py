"""Paged UPDATE and DELETE statements staged a batch at a time
(paged_statement_rows, paged_statement_batches), against a resident copy.

With a batch of a few hundred rows, random UPDATEs of non-key columns
and DELETEs over thousands of rows of a paged table with a secondary
index, a UNIQUE column and a CHECK constraint give the resident copy's
rows, inside and outside transactions, across savepoints, rollback,
checkpoints and reopening. A statement whose CHECK fails in a late batch
leaves nothing of its earlier batches. A statement that changes a key or
a UNIQUE column, or returns rows, keeps all its rows at once, as before.
Under a memory limit a large UPDATE that fails holding all its rows
succeeds a batch at a time, by default once a quarter of the limit is in
use: with room to spare it holds them all, as it does with batching off.
A DELETE keeps no rows, only slots. An INSERT stages its rows a batch at
a time too, unless its source reads the table: a duplicate key or a
UNIQUE value in a late batch, or ON CONFLICT DO NOTHING across batches,
behave as with all rows at once.
"""
from pathlib import Path
import importlib.util
import random
import sys
import tempfile

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)

CHECKS = [0]
ROWS = 6000
ALL = "SELECT * FROM t ORDER BY k"


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got[:3] if isinstance(got, list) else got,
                         want[:3] if isinstance(want, list) else want)


def outcome(db, sql):
    try:
        db.execute(sql)
        return "done"
    except dsadb.Error as e:
        return e.status


SCHEMA = ("CREATE TABLE t(k INT PRIMARY KEY, a INT, b TEXT, u INT UNIQUE, c INT CHECK (c < 1000000))",
          "CREATE INDEX t_a ON t(a)")


def seed(path, settings=()):
    with dsadb.connect(live=str(path)) as db:
        for sql in settings:
            db.execute(sql)
        for sql in SCHEMA:
            db.execute(sql)
        db.execute("INSERT INTO t SELECT value, value %% 97, 'row ' || CAST(value AS TEXT), value, value "
                   "FROM generate_series(1, %d)" % ROWS)
        db.vacuum_indexed()


def statement(rng):
    r = rng.random()
    low = rng.randint(1, ROWS)
    span = rng.choice([50, 400, 2500, ROWS])
    where = rng.choice(["k BETWEEN %d AND %d" % (low, low + span), "a = %d" % rng.randint(0, 96),
                        "k %% %d = %d" % (rng.randint(2, 7), rng.randint(0, 1)), "b LIKE 'row 1%'"])
    if r < 0.45:
        return "UPDATE t SET a = a + %d, b = b || 'x' WHERE %s" % (rng.randint(1, 3), where)
    if r < 0.6:
        # Fails in a late batch: rows past k 5000 break the CHECK.
        return "UPDATE t SET c = c + CASE WHEN k > 5000 THEN 1000000 ELSE 1 END WHERE %s" % where
    if r < 0.7:
        return "UPDATE t SET u = u + %d WHERE %s" % (ROWS * 10, where)
    if r < 0.75:
        return "UPDATE t SET a = 0 WHERE %s RETURNING k" % where
    if r < 0.9:
        return "DELETE FROM t WHERE %s" % where
    k = rng.randint(ROWS + 1, ROWS * 2)
    return "INSERT INTO t VALUES (%d, 1, 'new', %d, 1)" % (k, k)


def history(root):
    rng = random.Random(31)
    paged, shadow = root / "paged", root / "shadow"
    seed(paged, ("SET paged_secondary = on",))
    seed(shadow)
    seen = {}
    for epoch in range(6):
        with dsadb.connect(live=str(paged), paged_write=True) as p, dsadb.connect(live=str(shadow)) as r:
            p.execute("SET paged_secondary = on")
            p.execute("SET paged_statement_rows = 300")
            p.execute("SET paged_statement_batches = always")
            explicit = epoch % 2 == 1
            if explicit:
                for c in (p, r):
                    c.execute("BEGIN")
            for j in range(30):
                if explicit and j == 10:
                    for c in (p, r):
                        c.execute("SAVEPOINT s")
                if explicit and j == 20:
                    for c in (p, r):
                        c.execute("ROLLBACK TO s")
                sql = statement(rng)
                got, want = outcome(p, sql), outcome(r, sql)
                check(got, want, sql)
                seen[got] = seen.get(got, 0) + 1
                if j % 10 == 9:
                    check(p.execute(ALL), r.execute(ALL), (epoch, j))
            if explicit:
                for c in (p, r):
                    c.execute("COMMIT" if epoch != 3 else "ROLLBACK")
            if epoch == 2:
                p.execute("CHECKPOINT")
            check(p.execute(ALL), r.execute(ALL), ("epoch", epoch))
            p.integrity_check()
    assert seen.get("done", 0) > 60 and seen.get("CONSTRAINT", 0) > 5, seen
    with dsadb.connect(live=str(paged), reader=True) as p, dsadb.connect(live=str(shadow)) as r:
        check(p.execute(ALL), r.execute(ALL), "reopened")
    return seen


def batches_counted(root):
    """A batched statement's changes count all its rows; a failing one
    undoes its earlier batches."""
    path = root / "counted"
    seed(path, ("SET paged_secondary = on",))
    with dsadb.connect(live=str(path), paged_write=True) as db:
        db.execute("SET paged_secondary = on")
        db.execute("SET paged_statement_rows = 100")
        db.execute("SET paged_statement_batches = always")
        before = db.execute(ALL)
        cur = db.execute("UPDATE t SET a = a + 1 WHERE k <= 1000")
        check(db.execute("SELECT COUNT(*) FROM t WHERE a = k % 97 + 1 AND k <= 1000"), [(1000,)],
              "a thousand rows updated in ten batches")
        db.execute("UPDATE t SET a = a - 1 WHERE k <= 1000")
        check(db.execute(ALL), before, "and back")
        check(outcome(db, "UPDATE t SET c = c + CASE WHEN k = 5999 THEN 1000000 ELSE 1 END"), "CONSTRAINT",
              "the last batch's CHECK")
        check(db.execute(ALL), before, "no batch left behind")
        db.execute("BEGIN")
        db.execute("DELETE FROM t WHERE k > 100")
        check(db.execute("SELECT COUNT(*) FROM t"), [(100,)], "a batched delete")
        db.execute("ROLLBACK")
        check(db.execute(ALL), before, "rolled back")
        db.integrity_check()
        del cur


def memory(root):
    """Under a memory limit: all rows at once fail, a batch at a time
    succeeds with the same rows."""
    path = root / "memory"
    with dsadb.connect(live=str(path), memory_limit=1 << 30) as db:
        db.execute("SET paged_secondary = on")
        for sql in SCHEMA:
            db.execute(sql)
        for low in range(1, 200001, 50000):
            db.execute("INSERT INTO t SELECT value, value %% 97, 'a longer row of text ' || CAST(value AS TEXT), "
                       "value, value FROM generate_series(%d, %d)" % (low, low + 49999))
        db.vacuum_indexed()
    limit = 48 << 20
    with dsadb.connect(live=str(path), paged_write=True, memory_limit=limit) as db:
        db.execute("SET paged_secondary = on")
        db.execute("SET paged_statement_rows = 0")
        check(outcome(db, "UPDATE t SET a = a + 1 WHERE k % 2 = 0"), "LIMIT", "all rows at once")
    with dsadb.connect(live=str(path), paged_write=True, memory_limit=limit) as db:
        db.execute("SET paged_secondary = on")
        check(outcome(db, "UPDATE t SET a = a + 1 WHERE k % 2 = 0"), "done", "a batch at a time")
        check(db.execute("SELECT COUNT(*) FROM t WHERE a = k % 97 + 1"), [(100000,)], "every even row")
        db.integrity_check()
    peaks = {}
    for mode in ("memory", "always"):
        with dsadb.connect(live=str(path), paged_write=True, memory_limit=1 << 30) as db:
            db.execute("SET paged_secondary = on")
            db.execute("SET paged_statement_batches = %s" % mode)
            db.execute("BEGIN")
            check(outcome(db, "UPDATE t SET a = a + 1 WHERE k % 2 = 1"), "done", ("roomy", mode))
            check(db.execute("SELECT COUNT(*) FROM t WHERE a = k % 97 + 1"), [(200000,)], ("every row", mode))
            peaks[mode] = db.memory_stats["peak"]
            db.execute("ROLLBACK")
            db.execute("BEGIN")
            check(outcome(db, "DELETE FROM t WHERE k % 3 = 0"), "done", ("delete", mode))
            check(db.execute("SELECT COUNT(*) FROM t"), [(133334,)], ("deleted a third", mode))
            db.execute("ROLLBACK")
    assert peaks["memory"] > peaks["always"] * 1.5, peaks
    CHECKS[0] += 1


def inserts(root):
    """INSERTs in batches against a resident copy."""
    paged, shadow = root / "ins_paged", root / "ins_shadow"
    seed(paged, ("SET paged_secondary = on",))
    seed(shadow)
    statements = [
        "INSERT INTO t SELECT value + 10000, value % 97, 'ins', value + 10000, 1 FROM generate_series(1, 2500)",
        # A duplicate primary key in a late batch: nothing of the statement stays.
        "INSERT INTO t SELECT value + 20000, 1, 'dup', value + 20000, 1 FROM generate_series(1, 2000) "
        "UNION ALL SELECT 20005, 1, 'dup', 99999, 1",
        # A UNIQUE value already present, met in a late batch.
        "INSERT INTO t SELECT value + 30000, 1, 'uniq', CASE WHEN value = 1900 THEN 5 ELSE value + 30000 END, 1 "
        "FROM generate_series(1, 2000)",
        # A CHECK failing in a late batch.
        "INSERT INTO t SELECT value + 50000, 1, 'chk', value + 50000, CASE WHEN value = 1999 THEN 1000000 "
        "ELSE 1 END FROM generate_series(1, 2000)",
        # The source reads the table: no batches, each row once.
        "INSERT INTO t SELECT k + 60000, a, b, u + 60000, c FROM t WHERE k <= 3000",
    ]
    done = {}
    with dsadb.connect(live=str(paged), paged_write=True) as p, dsadb.connect(live=str(shadow)) as r:
        p.execute("SET paged_secondary = on")
        p.execute("SET paged_statement_rows = 300")
        p.execute("SET paged_statement_batches = always")
        for explicit in (False, True):
            if explicit:
                for c in (p, r):
                    c.execute("BEGIN")
                    c.execute("DELETE FROM t WHERE k > 6000")
                    c.execute("SAVEPOINT s")
            for sql in statements:
                got = outcome(p, sql)
                check(got, outcome(r, sql), sql)
                assert got in ("done", "CONSTRAINT"), (got, sql)
                done[got] = done.get(got, 0) + 1
                check(p.execute(ALL), r.execute(ALL), ("after", sql))
            if explicit:
                for c in (p, r):
                    c.execute("ROLLBACK TO s")
                check(p.execute(ALL), r.execute(ALL), "rolled back to the savepoint")
                for c in (p, r):
                    c.execute("COMMIT")
        p.integrity_check()
    assert done.get("done", 0) == 4 and done.get("CONSTRAINT", 0) == 6, done
    with dsadb.connect(live=str(paged), reader=True) as p, dsadb.connect(live=str(shadow)) as r:
        check(p.execute(ALL), r.execute(ALL), "inserts reopened")
    # Duplicates across batches skipped (a table with no other UNIQUE key).
    for path in (root / "skip_paged", root / "skip_shadow"):
        with dsadb.connect(live=str(path)) as db:
            db.execute("CREATE TABLE v(k INT PRIMARY KEY, a INT)")
            db.execute("INSERT INTO v SELECT value * 3, 0 FROM generate_series(1, 2000)")
            db.vacuum_indexed()
    skip = "INSERT INTO v SELECT value % 2500, value FROM generate_series(1, 5000) ON CONFLICT DO NOTHING"
    with dsadb.connect(live=str(root / "skip_paged"), paged_write=True) as p, \
            dsadb.connect(live=str(root / "skip_shadow")) as r:
        p.execute("SET paged_statement_rows = 300")
        p.execute("SET paged_statement_batches = always")
        check(outcome(p, skip), outcome(r, skip), skip)
        check(p.execute("SELECT * FROM v ORDER BY k"), r.execute("SELECT * FROM v ORDER BY k"), "skipped")
    # Under 48 MiB: all rows at once fail, batches pass.
    path = root / "ins_memory"
    seed(path, ("SET paged_secondary = on",))
    big = ("INSERT INTO t SELECT value + 10000, value % 97, 'a longer row of text ' || CAST(value AS TEXT), "
           "value + 10000, 1 FROM generate_series(1, 300000)")
    limit = 48 << 20
    with dsadb.connect(live=str(path), paged_write=True, memory_limit=limit) as db:
        db.execute("SET paged_secondary = on")
        db.execute("SET paged_statement_rows = 0")
        check(outcome(db, big), "LIMIT", "all inserted rows at once")
    with dsadb.connect(live=str(path), paged_write=True, memory_limit=limit) as db:
        db.execute("SET paged_secondary = on")
        check(outcome(db, big), "done", "inserted a batch at a time")
        check(db.execute("SELECT COUNT(*) FROM t"), [(ROWS + 300000,)], "every inserted row")
        db.integrity_check()


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    counts = history(root)
    batches_counted(root)
    memory(root)
    inserts(root)
print("paged statement batches: %d checks passed (%d done, %d refused)" %
      (CHECKS[0], counts.get("done", 0), counts.get("CONSTRAINT", 0)))
