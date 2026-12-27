"""Transactions beyond memory (RM10): prepared ones kept on disk, and a
paged writer's large mixed transaction with savepoints.

PREPARE TRANSACTION keeps the commit's segment in dsadb.prepared/; memory
keeps only a prepared transaction's name, owner and held tables, and
COMMIT PREPARED reads the segment back. Under a budget smaller than the
prepared segments together:

- each of several transactions, its own table's rows, prepares in turn,
  and the memory in use afterwards is the budget's, not the segments';
- a restart (the store opened again) lists them all, reading the files'
  headers and checking their CRCs without holding the segments;
- COMMIT PREPARED applies some, from any order, ROLLBACK PREPARED drops
  the others, and the rows are the committed ones;
- a file damaged in its segment fails COMMIT PREPARED (and the store's
  next opening) instead of applying;
- a process killed after PREPARE leaves the transaction to its next
  opening, which commits it.

A paged writer's transaction of many rounds, each a savepoint with
updates, inserts and deletes, nested savepoints released, some rounds
rolled back to their savepoints, commits under a small budget, matches a
resident copy, reopens so, and a process killed before its commit leaves
none of it.

Usage: python3 tests/transaction_memory.py MODULE
"""

from pathlib import Path
import importlib.util
import os
import random
import sys
import tempfile

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)

CHECKS = [0]
BUDGET = 24 << 20
TABLES = 8
ROWS = 3000          # about 3.6 MB of segment a transaction


def check(got, want, what):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((what, got, want))


def connect(path, **options):
    return dsadb.connect(live=str(path), memory_limit=BUDGET, max_prepared_transactions=16, **options)


def seed(path):
    with connect(path) as db:
        for t in range(TABLES):
            db.execute("CREATE TABLE t%d(k INT PRIMARY KEY, v TEXT)" % t)


def prepare(db, t, gid):
    db.execute("BEGIN")
    db.execute("INSERT INTO t%d SELECT value, repeat('x', 1200) || CAST(value AS TEXT) "
               "FROM generate_series(1, %d)" % (t, ROWS))
    db.execute("PREPARE TRANSACTION '%s'" % gid)


def prepared(db):
    return sorted(r[0] for r in db.execute("SELECT gid FROM pg_prepared_xacts"))


def counts(db):
    return [db.execute("SELECT COUNT(*) FROM t%d" % t)[0][0] for t in range(TABLES)]


def segments_beyond_memory(root):
    path = root / "store"
    seed(path)
    with connect(path) as db:
        baseline = db.memory_stats["used"]
        for t in range(TABLES):
            prepare(db, t, "g%d" % t)
            check(db.memory_stats["used"] < baseline + (4 << 20), True,
                  ("the prepared segments stay out of memory", t, db.memory_stats))
        files = sorted(os.listdir(path / "dsadb.prepared"))
        check(len(files), TABLES, "a file each")
        check(sum(os.path.getsize(path / "dsadb.prepared" / f) for f in files) > BUDGET, True,
              "the segments together pass the budget")
        check(counts(db), [0] * TABLES, "none of them visible")
    # A restart reads the headers and the CRCs, not the segments.
    with connect(path) as db:
        check(prepared(db), ["g%d" % t for t in range(TABLES)], "all listed after a restart")
        check(db.memory_stats["peak"] < BUDGET, True, ("the restart within the budget", db.memory_stats))
        for t in (5, 2):
            db.execute("COMMIT PREPARED 'g%d'" % t)
        for t in (0, 1, 3, 4, 6, 7):
            db.execute("ROLLBACK PREPARED 'g%d'" % t)
        want = [ROWS if t in (2, 5) else 0 for t in range(TABLES)]
        check(counts(db), want, "the committed rows")
        check(prepared(db), [], "none left")
        check(os.listdir(path / "dsadb.prepared"), [], "no files left")
    with connect(path) as db:
        check(counts(db), want, "the committed rows after a restart")
        check(db.execute("SELECT v FROM t5 WHERE k = 17"), [("x" * 1200 + "17",)], "a committed row")


def damaged(root):
    path = root / "damaged"
    seed(path)
    with connect(path) as db:
        prepare(db, 0, "bad")
        name = os.listdir(path / "dsadb.prepared")[0]
        f = path / "dsadb.prepared" / name
        data = bytearray(f.read_bytes())
        data[len(data) // 2] ^= 0x55
        f.write_bytes(bytes(data))
        try:
            db.execute("COMMIT PREPARED 'bad'")
            raise AssertionError("a damaged segment committed")
        except dsadb.Error as e:
            check("damaged" in str(e), True, ("COMMIT PREPARED refuses it", str(e)))
        check(counts(db)[0], 0, "nothing applied")
        check(prepared(db), ["bad"], "still prepared")
    try:
        connect(path).close()
        raise AssertionError("a store opened with a damaged prepared file")
    except dsadb.Error as e:
        check("damaged" in str(e), True, ("the opening refuses it", str(e)))


def killed(root):
    path = root / "killed"
    seed(path)
    pid = os.fork()
    if pid == 0:
        code = 3
        try:
            db = connect(path)
            prepare(db, 3, "survivor")
            code = 86
        except BaseException:
            code = 4
        os._exit(code)
    _, status = os.waitpid(pid, 0)
    check(os.WEXITSTATUS(status), 86, "the child prepared and died")
    with connect(path) as db:
        check(prepared(db), ["survivor"], "the prepared transaction survived")
        check(counts(db)[3], 0, "not visible before its commit")
        db.execute("COMMIT PREPARED 'survivor'")
        check(counts(db)[3], ROWS, "its rows after the commit")
    with connect(path) as db:
        check(counts(db)[3], ROWS, "and after a restart")
        check(prepared(db), [], "none left")


PAGED_BUDGET = 16 << 20
SUMS = "SELECT COUNT(*), SUM(a), SUM(LENGTH(b)), MIN(k), MAX(k) FROM t"


def rounds(seed, count, base=1000000):
    """The transaction's statements, round by round, its new keys past base."""
    rng = random.Random(seed)
    for i in range(1, count + 1):
        lo = rng.randint(1, 190000)
        sqls = ["SAVEPOINT s%d" % i,
                "UPDATE t SET a = a + 1, b = 'u%d' WHERE k BETWEEN %d AND %d" % (i, lo, lo + 3000),
                "INSERT INTO t SELECT value, %d, 'n' FROM generate_series(%d, %d)" %
                (i, base + i * 2000, base + i * 2000 + 1999)]
        if i % 3 == 0:
            sqls.append("DELETE FROM t WHERE k BETWEEN %d AND %d AND k %% 5 = 0" % (lo, lo + 2500))
        if i % 10 == 0:
            sqls += ["SAVEPOINT inner%d" % i, "UPDATE t SET a = a - 1 WHERE k = %d" % lo, "RELEASE inner%d" % i]
        if i % 7 == 0:
            sqls.append("ROLLBACK TO s%d" % i)
        yield sqls


def paged_seed(path):
    with dsadb.connect(live=str(path), memory_limit=1 << 30) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, a INT, b TEXT)")
        db.execute("INSERT INTO t SELECT value, value, repeat('y', 60) FROM generate_series(1, 200000)")
        db.vacuum_indexed()


def paged_savepoints(root):
    path, shadow = root / "paged", root / "paged_shadow"
    paged_seed(path)
    paged_seed(shadow)
    with dsadb.connect(live=str(path), paged_write=True, memory_limit=PAGED_BUDGET, write_memory=4096) as w, \
            dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
        for c in (w, r):
            c.execute("BEGIN")
        for sqls in rounds(9, 160):
            for sql in sqls:
                w.execute(sql)
                r.execute(sql)
        for c in (w, r):
            c.execute("COMMIT")
        check(w.memory_stats["peak"] <= PAGED_BUDGET, True, ("within the budget", w.memory_stats))
        print("transactions beyond memory: a paged transaction of 160 savepoints committed under %d MiB, "
              "peak %.1f MB" % (PAGED_BUDGET >> 20, w.memory_stats["peak"] / 1e6))
        want = r.execute(SUMS)
        check(w.execute(SUMS), want, "the paged writer as its resident copy")
    with dsadb.connect(live=str(path), paged_write=True, memory_limit=PAGED_BUDGET) as w:
        check(w.execute(SUMS), want, "reopened")
    with dsadb.connect(live=str(path), reader=True, memory_limit=PAGED_BUDGET) as c:
        check(c.execute(SUMS), want, "a reader")
    # Killed before its commit: none of it.
    pid = os.fork()
    if pid == 0:
        code = 3
        try:
            w = dsadb.connect(live=str(path), paged_write=True, memory_limit=PAGED_BUDGET, write_memory=4096)
            w.execute("BEGIN")
            for sqls in rounds(10, 40, 5000000):
                for sql in sqls:
                    w.execute(sql)
            code = 86
        except BaseException:
            code = 4
        os._exit(code)
    _, status = os.waitpid(pid, 0)
    check(os.WEXITSTATUS(status), 86, "killed before its commit")
    with dsadb.connect(live=str(path), paged_write=True, memory_limit=PAGED_BUDGET) as w:
        check(w.execute(SUMS), want, "none of the killed transaction")
        w.integrity_check()


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    segments_beyond_memory(root)
    damaged(root)
    killed(root)
    paged_savepoints(root)
print("transactions beyond memory: %d checks passed" % CHECKS[0])
