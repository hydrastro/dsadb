"""Online compaction: VACUUM on a paged writer writes its committed state
as the base of the store's next generation of files (dsadb.pages.N,
dsadb.wal.N, dsadb.idx.N and dsadb.instance.N) and publishes it by
renaming dsadb.generation; readers that opened the old files keep them.

- readers pinned across several compactions, readers opened after,
  writes after, secondary probes and UNIQUE checks, against a resident
  copy, and every mode reopening the result;
- a kill at each step of the publication (DSADB_TEST_COMPACTION_KILL):
  the store opens with the old generation or the new one, never neither,
  and the next writer removes the other's files;
- readers opening in a loop while the writer commits and compacts;
- catalogs with BIGINT keys, no key, empty tables, views and sequences;
- compact_ratio compacting a paged writer by itself;
- a tail on pages compacted under a small memory budget;
- an archive kept across a compaction recovering a base backup;
- a failure at each file the next generation needs, before publishing.

Usage: python3 tests/online_compaction.py MODULE
"""

from pathlib import Path
import importlib.util
import os
import random
import sys
import tempfile
import time

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)

CHECKS = [0]
ALL = "SELECT k, a, b, u FROM t ORDER BY k"
SCHEMA = ("CREATE TABLE t(k INT PRIMARY KEY, a INT, b TEXT, u INT UNIQUE)",
          "CREATE INDEX t_a ON t(a)")


def check(got, want, what):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((what, got if not isinstance(got, list) or len(got) < 8 else len(got),
                              want if not isinstance(want, list) or len(want) < 8 else len(want)))


def seed(path, rows, settings=("SET paged_secondary = on",)):
    with dsadb.connect(live=str(path), memory_limit=1 << 30) as db:
        for sql in settings + SCHEMA:
            db.execute(sql)
        db.execute("INSERT INTO t SELECT value, value %% 97, 'row ' || CAST(value AS TEXT), value "
                   "FROM generate_series(1, %d)" % rows)
        db.vacuum_indexed()


def writer(path, **options):
    w = dsadb.connect(live=str(path), paged_write=True, **options)
    w.execute("SET paged_secondary = on")
    return w


def members(path):
    return sorted(n for n in os.listdir(path) if n.startswith("dsadb.") and
                  n not in ("dsadb.ready", "dsadb.keys", "dsadb.generation"))


def one_generation(path, generation):
    suffix = "" if not generation else ".%d" % generation
    check(members(path), sorted(n + suffix for n in ("dsadb.idx", "dsadb.instance", "dsadb.pages", "dsadb.wal")),
          ("the files of generation", generation))


def pinned(root):
    """Readers keep the generation they opened through several compactions;
    the writer and readers opened later see each compaction's base."""
    paged, shadow = root / "pinned", root / "pinned_shadow"
    seed(paged, 20000)
    seed(shadow, 20000, ())
    r = dsadb.connect(live=str(shadow), memory_limit=1 << 30)
    w = writer(paged)
    views = []
    statements = ["UPDATE t SET a = a + 1 WHERE k % 3 = 0", "DELETE FROM t WHERE k % 7 = 0",
                  "INSERT INTO t SELECT value, value % 5, 'new', value FROM generate_series(30001, 31000)",
                  "UPDATE t SET b = 'changed' WHERE k % 11 = 0", "DELETE FROM t WHERE k BETWEEN 100 AND 400",
                  "UPDATE t SET u = u + 100000 WHERE k % 13 = 0"]
    for generation, sql in enumerate(statements, 1):
        for c in (w, r):
            c.execute(sql)
        reader = dsadb.connect(live=str(paged), reader=True)
        views.append((reader, r.execute(ALL)))
        tail = w.live_tail_stats
        check(tail is not None and tail["memory_slots"] > 0, True, ("a tail before", generation))
        w.execute("VACUUM" if generation % 2 else "VACUUM (INDEXED)")
        stats = w.live_view_stats
        check((stats["generation"], stats["compactions"], stats["wal_pages"]), (generation, generation, 2),
              "the writer's next generation")
        check(w.live_tail_stats, None, ("no tail after", generation))
        check(w.execute(ALL), r.execute(ALL), ("the writer after", generation))
        one_generation(paged, generation)
        for old, rows in views:
            check(old.execute(ALL), rows, ("a pinned reader", generation))
        check(w.execute("SELECT k FROM t WHERE a = 5 ORDER BY k"), r.execute("SELECT k FROM t WHERE a = 5 ORDER BY k"),
              ("secondary probe", generation))
        plan = " ".join(str(row[0]) for row in w.execute("EXPLAIN SELECT k FROM t WHERE a = 5"))
        check("SECONDARY KEY" in plan, True, ("the probe keeps its postings", plan))
    try:
        w.execute("INSERT INTO t VALUES (99999, 1, 'dup', 15)")
        raise AssertionError("UNIQUE after compactions")
    except dsadb.Error as e:
        check("violates unique constraint" in str(e), True, ("UNIQUE after compactions", str(e)))
    for c in (w, r):
        c.execute("INSERT INTO t VALUES (99999, 1, 'last', 999999)")
    with dsadb.connect(live=str(paged), reader=True) as fresh:
        check(fresh.execute(ALL), r.execute(ALL), "a reader after the last commit")
        check(fresh.live_view_stats["generation"], len(statements), "it opens the last generation")
    try:
        views[0][0].execute("VACUUM")
        raise AssertionError("VACUUM on a reader")
    except dsadb.Error:
        CHECKS[0] += 1
    w.execute("BEGIN")
    try:
        w.execute("VACUUM")
        raise AssertionError("VACUUM in a transaction")
    except dsadb.Error:
        CHECKS[0] += 1
    w.execute("ROLLBACK")
    w.integrity_check()
    expected = r.execute(ALL)
    for old, _ in views:
        old.close()
    w.close()
    r.close()
    for mode in (dict(reader=True), dict(paged_write=True), {}):
        with dsadb.connect(live=str(paged), memory_limit=1 << 30, **mode) as db:
            check(db.execute(ALL), expected, ("reopened", mode))


def kills(root):
    """A kill at each step of the publication: 1 the image and index
    written, 2 the generation complete, 3 just published, 4 the old files
    removed. The store opens with the old generation through 2 and the new
    one from 3; the next writer removes the other generation's files."""
    for point in (1, 2, 3, 4):
        paged = root / ("kill%d" % point)
        seed(paged, 5000)
        with writer(paged) as w:
            w.execute("UPDATE t SET a = a + 1 WHERE k % 3 = 0")
            w.execute("VACUUM")
            w.execute("DELETE FROM t WHERE k % 13 = 1")
            expected = w.execute(ALL)
        old = dsadb.connect(live=str(paged), reader=True)
        pid = os.fork()
        if pid == 0:
            code = 3
            try:
                w = writer(paged)
                os.environ["DSADB_TEST_COMPACTION_KILL"] = str(point)
                w.execute("VACUUM")
            except BaseException:
                code = 4
            os._exit(code)
        _, status = os.waitpid(pid, 0)
        check(os.WEXITSTATUS(status), 86, ("killed at", point))
        check(old.execute(ALL), expected, ("a reader of the killed writer's files", point))
        generation = 1 if point < 3 else 2
        with dsadb.connect(live=str(paged), reader=True) as r:
            check((r.live_view_stats["generation"], r.execute(ALL)), (generation, expected), ("reopened", point))
        with writer(paged) as w:
            check(w.execute(ALL), expected, ("a writer after the kill", point))
            w.integrity_check()
            w.execute("INSERT INTO t VALUES (90000, 1, 'after', 90000)")
            expected = w.execute(ALL)
        one_generation(paged, generation)
        old.close()
        with dsadb.connect(live=str(paged), memory_limit=1 << 30) as db:
            check(db.execute(ALL), expected, ("resident after the kill", point))


def race(root, seconds=4.0):
    """Readers open in a loop while the writer moves amounts between rows and
    compacts every 100 commits: every reader opens, on some generation, and
    sees the total."""
    path = root / "race"
    n = 1000
    with dsadb.connect(live=str(path)) as db:
        db.execute("CREATE TABLE acct(k INT PRIMARY KEY, v INT)")
        db.execute("INSERT INTO acct SELECT value, 100 FROM generate_series(1, %d)" % n)
        db.vacuum_indexed()
    children = []
    for i in range(2):
        pid = os.fork()
        if pid == 0:
            failures = opens = 0
            generations = set()
            end = time.time() + seconds
            while time.time() < end:
                try:
                    with dsadb.connect(live=str(path), reader=True) as r:
                        failures += r.execute("SELECT COUNT(*), SUM(v) FROM acct") != [(n, 100 * n)]
                        generations.add(r.live_view_stats["generation"])
                    opens += 1
                except dsadb.Error as e:
                    failures += "BUSY" not in str(e).upper()
            os._exit(0 if not failures and opens and len(generations) > 1 else 1)
        children.append(pid)
    rng = random.Random(5)
    w = dsadb.connect(live=str(path), paged_write=True)
    commits = 0
    end = time.time() + seconds
    while time.time() < end:
        a, b = rng.randint(1, n), rng.randint(1, n)
        try:
            w.execute("BEGIN")
            w.execute("UPDATE acct SET v = v - 3 WHERE k = %d" % a)
            w.execute("UPDATE acct SET v = v + 3 WHERE k = %d" % b)
            w.execute("COMMIT")
            commits += 1
        except dsadb.Error as e:
            # A reader capturing the log as the commit appended: again.
            if "BUSY" not in str(e).upper() and "captures" not in str(e):
                raise
            try:
                w.execute("ROLLBACK")
            except dsadb.Error:
                pass
            continue
        if commits % 100 == 0:
            w.execute("VACUUM")
    check(w.execute("SELECT COUNT(*), SUM(v) FROM acct"), [(n, 100 * n)], "the writer's total")
    check(w.live_view_stats["generation"] > 1, True, "the writer compacted")
    w.close()
    for pid in children:
        _, status = os.waitpid(pid, 0)
        check(os.WEXITSTATUS(status), 0, "readers opened through compactions")


def catalogs(root):
    """BIGINT keys (64-bit index keys), a keyless table, an empty one, one
    whose rows were all deleted, a view and a sequence."""
    path = root / "catalogs"
    queries = ["SELECT * FROM big ORDER BY k", "SELECT * FROM nokey ORDER BY a, b", "SELECT * FROM empty ORDER BY k",
               "SELECT * FROM gone ORDER BY k", "SELECT * FROM v ORDER BY k"]
    with dsadb.connect(live=str(path)) as db:
        db.execute("SET paged_bigint_keys = on")
        db.execute("SET paged_secondary = on")
        db.execute("CREATE TABLE big(k BIGINT PRIMARY KEY, x INT, t TEXT)")
        db.execute("INSERT INTO big SELECT value * 4294967296 + value, value, repeat('w', value % 50) "
                   "FROM generate_series(1, 3000)")
        db.execute("CREATE TABLE nokey(a INT, b TEXT)")
        db.execute("INSERT INTO nokey SELECT value % 10, 'n' || CAST(value AS TEXT) FROM generate_series(1, 500)")
        db.execute("CREATE TABLE empty(k INT PRIMARY KEY, y INT UNIQUE)")
        db.execute("CREATE TABLE gone(k INT PRIMARY KEY, z INT)")
        db.execute("INSERT INTO gone SELECT value, value FROM generate_series(1, 100)")
        db.execute("CREATE VIEW v AS SELECT k, x FROM big WHERE x < 10")
        db.execute("CREATE SEQUENCE seq")
        db.execute("SELECT nextval('seq')")
        db.vacuum_indexed()
    w = writer(path)
    w.execute("SET paged_bigint_keys = on")
    w.execute("UPDATE big SET x = x + 1000 WHERE x % 4 = 0")
    w.execute("INSERT INTO big VALUES (9223372036854775000, -1, 'top')")
    w.execute("INSERT INTO nokey VALUES (99, 'late')")
    w.execute("DELETE FROM nokey WHERE a = 3")
    w.execute("INSERT INTO empty VALUES (1, 10), (2, 20)")
    w.execute("DELETE FROM gone")
    before = [w.execute(q) for q in queries]
    w.execute("VACUUM")
    check([w.execute(q) for q in queries], before, "the catalog after a compaction")
    w.execute("INSERT INTO empty VALUES (3, 30)")
    try:
        w.execute("INSERT INTO empty VALUES (4, 30)")
        raise AssertionError("UNIQUE on a compacted empty table")
    except dsadb.Error as e:
        check("violates unique constraint" in str(e), True, str(e))
    w.execute("INSERT INTO gone VALUES (5, 5)")
    w.execute("INSERT INTO big VALUES (-9223372036854775000, -2, 'bottom')")
    check(w.execute("SELECT k FROM big WHERE k > 9000000000000000000 OR k < -9000000000000000000 ORDER BY k"),
          [(-9223372036854775000,), (9223372036854775000,)], "64-bit keys after")
    w.execute("VACUUM")
    expected = [w.execute(q) for q in queries]
    w.integrity_check()
    w.close()
    with dsadb.connect(live=str(path), reader=True) as r:
        check([r.execute(q) for q in queries], expected, "a reader of the catalog")
    with dsadb.connect(live=str(path)) as db:
        check([db.execute(q) for q in queries], expected, "resident")
        check(db.execute("SELECT nextval('seq')"), [(2,)], "the sequence's state")


def automatic(root):
    """compact_ratio: a paged writer compacts by itself once its changes
    since the base outnumber its rows that many times (and 65536)."""
    path = root / "automatic"
    seed(path, 2000)
    expected = [(k, k % 97 + 40) for k in range(1, 2001)]
    with writer(path) as w:
        w.execute("SET compact_ratio = 1")
        for i in range(40):
            w.execute("UPDATE t SET a = a + 1")
        # A writer publishes a completed background compaction on a later
        # commit. Keep that path moving without changing the expected rows.
        deadline = time.monotonic() + 15
        while w.compaction_stats["running"]:
            if time.monotonic() >= deadline:
                raise AssertionError(("automatic compaction timed out", w.compaction_stats, w.live_view_stats))
            time.sleep(0.015)
            w.execute("UPDATE t SET a = a WHERE k = 1")
        background = w.compaction_stats
        check(background["abandoned"], 0, ("abandoned compactions", background))
        check(background["finished"], background["started"], ("unfinished compactions", background))
        stats = w.live_view_stats
        check(stats["compactions"] >= 1 and stats["generation"] == stats["compactions"], True,
              ("compacted by itself", stats))
        check(w.execute("SELECT SUM(a) FROM t"), [(sum(a for k, a in expected),)], "the rows after")
    with dsadb.connect(live=str(path)) as r:
        check(r.execute("SELECT k, a FROM t ORDER BY k"), expected, "automatically compacted rows reopened")
    seed(root / "manual", 2000)
    with writer(root / "manual") as w:
        w.execute("SET compact_ratio = 0")
        for i in range(40):
            w.execute("UPDATE t SET a = a + 1")
        check(w.live_view_stats["compactions"], 0, "compact_ratio 0: only VACUUM")
        check(w.compaction_stats["started"], 0, "compact_ratio 0 started no background work")


def bounded(root):
    """A tail on pages (paged_tail_rows at its least) compacted under 32 MiB,
    against a resident copy; the reader opened after replays nothing."""
    paged, shadow = root / "bounded", root / "bounded_shadow"
    seed(paged, 120000)
    seed(shadow, 120000, ())
    with writer(paged, memory_limit=32 << 20) as w, dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
        w.execute("SET paged_tail_rows = 4096")
        w.execute("SET compact_ratio = 0")
        w.execute("SET paged_runs = off")
        for c in (w, r):
            c.execute("UPDATE t SET a = a + 1 WHERE k % 2 = 0")
            c.execute("DELETE FROM t WHERE k % 9 = 0")
        tail = w.live_tail_stats
        check(tail["page_slots"] > 0 and tail["moves"] > 0, True, ("the tail on pages", tail))
        w.execute("VACUUM")
        check(w.memory_stats["peak"] < 32 << 20, True, "within the budget")
        check(w.execute(ALL), r.execute(ALL), "after compacting the tail on pages")
        for c in (w, r):
            c.execute("UPDATE t SET b = 'again' WHERE k % 5 = 0")
        check(w.execute(ALL), r.execute(ALL), "writes after")
        expected = r.execute(ALL)
    with dsadb.connect(live=str(paged), reader=True, memory_limit=4 << 20) as small:
        check(small.execute(ALL), expected, "a reader under 4 MiB after")
        check(small.memory_stats["peak"] < 4 << 20, True, "the reader's replay is the last commit's")


def failures(root):
    """Each file the next generation needs, blocked by a directory of its
    name: the compaction fails before publishing, removes what it made, and
    the writer goes on with its files; unblocked, it compacts."""
    for blocker in ("dsadb.instance.1.new", "dsadb.idx.1", "dsadb.wal.1", "dsadb.generation.new"):
        path = root / ("blocked-" + blocker)
        seed(path, 3000)
        with writer(path) as w:
            w.execute("UPDATE t SET a = a + 1 WHERE k % 5 = 0")
            (path / blocker).mkdir()
            try:
                w.execute("VACUUM")
                raise AssertionError(("compacted past", blocker))
            except dsadb.Error:
                CHECKS[0] += 1
            check(sorted(n for n in os.listdir(path) if n.endswith(".1") and n != blocker), [],
                  ("nothing of the next generation left", blocker))
            w.execute("UPDATE t SET a = a + 1 WHERE k = 2")
            expected = w.execute(ALL)
            (path / blocker).rmdir()
            w.execute("VACUUM")
            check((w.live_view_stats["generation"], w.execute(ALL)), (1, expected), ("then compacted", blocker))


def archived(root):
    """An archive kept by the paged writer across an online compaction: a
    base backup taken before it recovers to the writer's last commit (the
    compaction renumbers slots as any compaction does)."""
    path, archive, base = root / "archived", root / "archive", root / "archived_base"
    with dsadb.connect(live=str(path)) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, v INT)")
        db.execute("INSERT INTO t SELECT value, value FROM generate_series(1, 1000)")
        db.vacuum_indexed()
        db.backup(str(base))
    with dsadb.connect(live=str(path), paged_write=True) as w:
        w.archive(str(archive))
        w.execute("UPDATE t SET v = v + 1 WHERE k % 2 = 0")
        w.execute("DELETE FROM t WHERE k % 5 = 0")
        w.execute("VACUUM")
        w.execute("UPDATE t SET v = -v WHERE k % 3 = 0")
        w.execute("INSERT INTO t VALUES (5000, 5)")
        w.execute("DELETE FROM t WHERE k = 999")
        expected = w.execute("SELECT * FROM t ORDER BY k")
    with dsadb.connect(live=str(base)) as db:
        db.recover(str(archive))
        check(db.execute("SELECT * FROM t ORDER BY k"), expected, "recovered across the compaction")


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    archived(root)
    failures(root)
    pinned(root)
    kills(root)
    race(root)
    catalogs(root)
    automatic(root)
    bounded(root)
print("online compaction: %d checks passed" % CHECKS[0])
