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
behave as with all rows at once. COPY ... FROM reads its file copy_rows
rows at a time into the same batches: a duplicate key, a UNIQUE value, a
CHECK or a value that does not convert in a late piece leaves nothing,
as do the same files read whole, and under 48 MiB a file that fails
read whole goes in a piece at a time. Under 48 MiB a large statement's
undo before-images go to pages, and rollbacks restore from them.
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


def copies(root):
    """COPY ... FROM in pieces against the same files read whole, into a
    resident copy."""
    paged, shadow = root / "copy_paged", root / "copy_shadow"
    seed(paged, ("SET paged_secondary = on",))
    seed(shadow)

    def write(name, lines):
        path = root / name
        path.write_text("".join(lines))
        return str(path)

    rows = ["%d,%d,\"piece, %d\nline\",%d,1\n" % (k + 10000, k % 97, k, k + 10000) for k in range(1, 2501)]
    files = [
        ("clean", write("clean.csv", rows), ""),
        ("a duplicate key late", write("dup.csv", rows + ["10007,1,dup,99999,1\n"]), ""),
        ("a UNIQUE value late", write("uniq.csv", rows[:2300] + ["99995,1,uniq,5,1\n"] + rows[2300:]), ""),
        ("a CHECK late", write("chk.csv", rows[:2400] + ["99998,1,chk,99998,1000000\n"]), ""),
        ("a value late that does not convert", write("bad.csv", rows + ["99997,x,bad,99997,1\n"]), ""),
        ("skipped", write("skip.csv", rows[:1000] + ["99996,x,bad,99996,1\n"] + rows[1000:]),
         ", ON_ERROR ignore"),
        ("a header", write("head.csv", ["k,a,b,u,c\n"] + rows), ", HEADER MATCH"),
    ]
    done = {}
    with dsadb.connect(live=str(paged), paged_write=True) as p, dsadb.connect(live=str(shadow)) as r:
        p.execute("SET paged_secondary = on")
        p.execute("SET paged_statement_rows = 300")
        p.execute("SET paged_statement_batches = always")
        for pieces in (0, 7, 250, 4096):
            for c in (p, r):
                c.execute("SET copy_rows = %d" % pieces)
            for name, path, options in files:
                for where in ("", " WHERE k % 3 <> 0"):
                    sql = "COPY t FROM '%s' (FORMAT csv%s)%s" % (path, options, where)
                    for c in (p, r):
                        c.execute("BEGIN")
                    got = outcome(p, sql)
                    check(got, outcome(r, sql), (pieces, name, where))
                    done[got] = done.get(got, 0) + 1
                    check(p.execute(ALL), r.execute(ALL), ("after", pieces, name, where))
                    for c in (p, r):
                        c.execute("ROLLBACK")
        check(p.execute(ALL), r.execute(ALL), "rolled back")
        for c in (p, r):
            c.execute("SET copy_rows = 7")
            c.execute("COPY t FROM '%s' (FORMAT csv) WHERE k %% 2 = 0" % files[0][1])
        check(p.execute(ALL), r.execute(ALL), "committed")
        p.integrity_check()
    assert done == {"done": 24, "CONSTRAINT": 24, "TYPE": 8}, done
    with dsadb.connect(live=str(paged), reader=True) as p, dsadb.connect(live=str(shadow)) as r:
        check(p.execute(ALL), r.execute(ALL), "copies reopened")
    # Under 48 MiB: the file read whole fails, in pieces it goes in.
    path = root / "copy_memory"
    seed(path, ("SET paged_secondary = on",))
    big = write("big.csv", ["%d,%d,a longer row of text %d,%d,1\n" % (k + 10000, k % 97, k, k + 10000)
                            for k in range(1, 300001)])
    limit = 48 << 20
    with dsadb.connect(live=str(path), paged_write=True, memory_limit=limit) as db:
        db.execute("SET paged_secondary = on")
        db.execute("SET copy_rows = 0")
        check(outcome(db, "COPY t FROM '%s' (FORMAT csv)" % big), "LIMIT", "the file read whole")
    with dsadb.connect(live=str(path), paged_write=True, memory_limit=limit) as db:
        db.execute("SET paged_secondary = on")
        check(outcome(db, "COPY t FROM '%s' (FORMAT csv)" % big), "done", "the file in pieces")
        check(db.execute("SELECT COUNT(*), SUM(CAST(u AS BIGINT)) FROM t"),
              [(ROWS + 300000, ROWS * (ROWS + 1) // 2 + 300000 * 10000 + 300000 * 300001 // 2)], "every copied row")
        db.integrity_check()


def undo_pages(root):
    """Under 48 MiB a large statement's undo before-images go to the
    writer's private pages; ROLLBACK TO a savepoint and ROLLBACK restore
    the tail from them as from memory, against a resident copy."""
    paged, shadow = root / "undo_paged", root / "undo_shadow"
    for path, settings in ((paged, ("SET paged_secondary = on",)), (shadow, ())):
        with dsadb.connect(live=str(path), memory_limit=1 << 30) as db:
            for sql in settings + SCHEMA:
                db.execute(sql)
            db.execute("INSERT INTO t SELECT value, value % 97, 'row ' || CAST(value AS TEXT), value, value "
                       "FROM generate_series(1, 200000)")
            db.vacuum_indexed()
    with dsadb.connect(live=str(paged), paged_write=True, memory_limit=48 << 20) as p, \
            dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
        p.execute("SET paged_secondary = on")
        for c in (p, r):
            c.execute("BEGIN")
            c.execute("UPDATE t SET a = a + 1 WHERE k % 2 = 0")
        stats = p.paged_spill_stats
        check(stats["undo_pages"] > 0, True, ("before-images on pages", stats))
        for c in (p, r):
            c.execute("SAVEPOINT s")
            c.execute("DELETE FROM t WHERE k % 3 = 0")
            c.execute("UPDATE t SET b = 'changed' WHERE k % 5 = 0")
        check(p.execute("SELECT COUNT(*), SUM(a) FROM t WHERE b = 'changed'"),
              r.execute("SELECT COUNT(*), SUM(a) FROM t WHERE b = 'changed'"), "inside the savepoint")
        for c in (p, r):
            c.execute("ROLLBACK TO s")
        check(p.execute(ALL), r.execute(ALL), "rolled back to the savepoint from pages")
        check(p.execute("SELECT k FROM t WHERE a = 5 ORDER BY k"), r.execute("SELECT k FROM t WHERE a = 5 ORDER BY k"),
              "secondary probe after the rollback")
        for c in (p, r):
            c.execute("ROLLBACK")
        check(p.execute(ALL), r.execute(ALL), "rolled back from pages")
        check(p.paged_spill_stats["undo_pages"], 0, "the undo pages let go")
        for c in (p, r):
            c.execute("UPDATE t SET c = c + 1 WHERE k % 4 = 1")
        check(p.execute(ALL), r.execute(ALL), "committed after")
        p.integrity_check()
    with dsadb.connect(live=str(paged), reader=True) as p, \
            dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
        check(p.execute(ALL), r.execute(ALL), "undo pages reopened")
    # Killed with its undo on pages: before the commit nothing of it
    # survives, after it everything does.
    for commit in (False, True):
        pid = os.fork()
        if pid == 0:
            try:
                p = dsadb.connect(live=str(paged), paged_write=True, memory_limit=48 << 20)
                p.execute("SET paged_secondary = on")
                p.execute("BEGIN")
                p.execute("UPDATE t SET c = c + 7 WHERE k % 2 = 1")
                code = 0 if p.paged_spill_stats["undo_pages"] > 0 else 3
                if commit:
                    p.execute("COMMIT")
            except BaseException:
                code = 4
            os._exit(code)
        _, status = os.waitpid(pid, 0)
        check(os.WEXITSTATUS(status), 0, ("killed with undo pages", commit))
        with dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
            if commit:
                r.execute("UPDATE t SET c = c + 7 WHERE k % 2 = 1")
            expected = r.execute(ALL)
        with dsadb.connect(live=str(paged), paged_write=True, memory_limit=48 << 20) as p:
            check(p.execute(ALL), expected, ("reopened after the kill", commit))
            p.integrity_check()


def merged_undo_pages(root):
    """One-row statements merge their undo records; under 8 MiB a merged
    record grows past 64 KiB and goes to the undo pages, which a single
    one-row record never does. ROLLBACK TO a savepoint between merged
    runs, the runs after it, ROLLBACK and COMMIT agree with a resident
    copy, and so does the store reopened."""
    paged, shadow = root / "merged_paged", root / "merged_shadow"
    for path, settings in ((paged, ("SET paged_secondary = on",)), (shadow, ())):
        with dsadb.connect(live=str(path), memory_limit=1 << 30) as db:
            for sql in settings + SCHEMA:
                db.execute(sql)
            db.execute("INSERT INTO t SELECT value, value % 97, 'row ' || CAST(value AS TEXT), value, value "
                       "FROM generate_series(1, 30000)")
            db.vacuum_indexed()
    for end in ("ROLLBACK", "COMMIT"):
        with dsadb.connect(live=str(paged), paged_write=True, memory_limit=8 << 20) as p, \
                dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
            pair = (p, r)
            p.execute("SET paged_secondary = on")
            for c in pair:
                c.execute("BEGIN")
            for k in range(1, 9001):
                for c in pair:
                    c.execute("UPDATE t SET a = a + 1 WHERE k = ?", (k,))
            stats = p.paged_spill_stats
            check(stats["undo_pages"] > 0, True, ("merged before-images on pages", stats))
            for c in pair:
                c.execute("SAVEPOINT s")
            for k in range(9001, 12001):
                for c in pair:
                    c.execute("UPDATE t SET b = 'after' WHERE k = ?", (k,))
                    if k % 7 == 0:
                        c.execute("DELETE FROM t WHERE k = ?", (k - 9000,))
            check(p.execute(ALL), r.execute(ALL), "inside the savepoint")
            for c in pair:
                c.execute("ROLLBACK TO s")
            check(p.execute(ALL), r.execute(ALL), "rolled back to the savepoint past merged records")
            for k in range(20001, 26001):
                for c in pair:
                    c.execute("UPDATE t SET c = c + 1 WHERE k = ?", (k,))
            check(p.execute(ALL), r.execute(ALL), "runs after the rollback")
            for c in pair:
                c.execute(end)
            check(p.execute(ALL), r.execute(ALL), ("after " + end, p.paged_spill_stats))
            check(p.paged_spill_stats["undo_pages"], 0, "the undo pages let go")
            p.integrity_check()
    with dsadb.connect(live=str(paged), reader=True) as p, \
            dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
        check(p.execute(ALL), r.execute(ALL), "merged undo reopened")


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    counts = history(root)
    batches_counted(root)
    memory(root)
    inserts(root)
    copies(root)
    undo_pages(root)
    merged_undo_pages(root)
print("paged statement batches: %d checks passed (%d done, %d refused)" %
      (CHECKS[0], counts.get("done", 0), counts.get("CONSTRAINT", 0)))
