"""Durable runs of paged tables' change tails (paged_runs, W03).

After a commit a paged writer writes its tables' changed slots as an
immutable sorted run once they pass paged_run_rows; four runs of like
size merge, and past paged_run_limit runs all do. Opening reads the runs
and replays only the segments after the newest.

- random histories (updates of ranges, deletes, inserts, key changes)
  against a resident copy, with runs flushed and merged, readers opened
  between them and readers kept open across merges;
- a kill at each step of a flush and of a merge
  (DSADB_TEST_RUN_KILL=1 to 4): the store opens with every commit, and
  the next writer removes the runs no manifest names;
- opening with runs against replaying the same history without them,
  and under a budget too small for the runs' bitmaps and filters;
- secondary probes and ordered reads through the runs' codes and keys;
- readers opening in a loop while the writer flushes and merges;
- no runs over a schema change or a sequence's step until a compaction;
- a run's file or the manifest blocked: the changes stay in the tail;
- a merge spread over commits, readers during it, a writer closed in it;
- statements cached until the budget is spent: the one that runs out of
  memory comes undone and runs again;
- a flush in the background (paged_flush_background, the default): a child
  kept at work over many commits (DSADB_TEST_FLUSH_CHILD=delay:N) while the
  writer and readers read the frozen changes under the new ones, a child
  that fails or dies (the changes come back into the tail), the writer
  closed, compacted or killed with a child at work, and the commit that
  forks not waiting for the run.

Each part runs with paged_flush_background on, and the parts whose flushes
it changes with it off too.

Usage: python3 tests/paged_runs.py MODULE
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
PROBES = ["SELECT k FROM t WHERE a = 5 ORDER BY k",
          "SELECT k, b FROM t WHERE a IN (3, 4) AND k < 9000 ORDER BY k",
          "SELECT k FROM t WHERE k BETWEEN 100 AND 5000 ORDER BY k DESC LIMIT 9",
          "SELECT k FROM t WHERE k >= 29990 ORDER BY k LIMIT 9",
          "SELECT COUNT(*), SUM(a), MIN(k), MAX(k) FROM t",
          "SELECT k, u FROM t WHERE u BETWEEN 1000 AND 1100 ORDER BY u"]


def check(got, want, what):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((what, got if not isinstance(got, list) or len(got) < 8 else len(got),
                              want if not isinstance(want, list) or len(want) < 8 else len(want)))


def seed(path, rows=30000, secondary=True):
    with dsadb.connect(live=str(path), memory_limit=1 << 30) as db:
        if secondary:
            db.execute("SET paged_secondary = on")
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, a INT, b TEXT, u INT UNIQUE)")
        db.execute("CREATE INDEX t_a ON t(a)")
        db.execute("INSERT INTO t SELECT value, value %% 97, 'r' || CAST(value AS TEXT), value "
                   "FROM generate_series(1, %d)" % rows)
        db.vacuum_indexed()


# paged_flush_background for the writers of the run (main runs both).
MODE = ["on"]


def writer(path, **options):
    w = dsadb.connect(live=str(path), paged_write=True, **options)
    w.execute("SET paged_secondary = on")
    w.execute("SET paged_run_rows = 4096")
    w.execute("SET compact_ratio = 0")
    w.execute("SET paged_flush_background = " + MODE[0])
    return w


def settled(w):
    """The writer's tail statistics once a flush in the background ended:
    CHECKPOINT waits for it first, even when readers then defer it."""
    try:
        w.execute("CHECKPOINT")
    except dsadb.Error as e:
        if "deferred" not in str(e):
            raise
    check(w.live_tail_stats["flushing"], 0, "no flush in the background after a checkpoint")
    return w.live_tail_stats


def compare(c, r, what):
    check(c.execute(ALL), r.execute(ALL), (what, "rows"))
    for sql in PROBES:
        check(c.execute(sql), r.execute(sql), (what, sql))
    for k in (1, 2, 17, 4242, 29999, 30001, 100123):
        sql = "SELECT * FROM t WHERE k = %d" % k
        check(c.execute(sql), r.execute(sql), (what, sql))


class History:
    def __init__(self, seed, fresh=40000):
        self.rng = random.Random(seed)
        self.fresh = fresh
        self.round = 0

    def statements(self):
        rng = self.rng
        self.round += 1
        lo = rng.randint(1, 30000)
        sqls = ["UPDATE t SET a = a + 1, b = 'v%d' WHERE k BETWEEN %d AND %d" % (self.round, lo,
                                                                                lo + rng.randint(50, 2500))]
        if self.round % 3 == 0:
            sqls.append("DELETE FROM t WHERE k %% 19 = %d AND k BETWEEN %d AND %d" %
                        (self.round % 19, lo, lo + 4000))
        if self.round % 4 == 1:
            sqls.append("INSERT INTO t SELECT value, value %% 7, 'n', value + 1000000 FROM generate_series(%d, %d)" %
                        (self.fresh, self.fresh + rng.randint(100, 900)))
            self.fresh += 1000
        if self.round % 5 == 2:
            sqls.append("UPDATE t SET k = k + 200000 WHERE k BETWEEN %d AND %d" % (lo, lo + rng.randint(5, 60)))
        if self.round % 7 == 3:
            sqls.append("UPDATE t SET u = u + 5000000 WHERE k BETWEEN %d AND %d" % (lo, lo + 200))
        return sqls


def apply(conns, sqls):
    for c in conns:
        c.execute("BEGIN")
        for sql in sqls:
            c.execute(sql)
        c.execute("COMMIT")


def histories(root):
    """Random histories through flushes, tier merges and full merges, with
    readers opened between commits and kept open across merges."""
    paged, shadow = root / "history", root / "history_shadow"
    seed(paged)
    seed(shadow, secondary=False)
    r = dsadb.connect(live=str(shadow), memory_limit=1 << 30)
    w = writer(paged)
    w.execute("SET paged_run_limit = 6")
    h = History(11)
    pinned = []
    for i in range(60):
        apply((w, r), h.statements())
        if i % 10 == 9:
            compare(w, r, ("writer", i))
            with dsadb.connect(live=str(paged), reader=True) as fresh:
                compare(fresh, r, ("a reader", i))
            reader = dsadb.connect(live=str(paged), reader=True)
            pinned.append((reader, r.execute(ALL), r.execute(PROBES[0])))
        if i == 30:
            # The writer opens again: it reads the runs and goes on.
            w.close()
            w = writer(paged)
            w.execute("SET paged_run_limit = 6")
            compare(w, r, "the writer reopened")
    stats = settled(w)
    check(stats["flushes"] > 0 and stats["merges"] > 0 and stats["runs"] > 0, True, ("runs written", stats))
    manifest(paged, "after the histories")
    # An online compaction folds the runs into the next base; the readers
    # keep the runs and files they opened.
    w.execute("VACUUM")
    stats = w.live_tail_stats
    check((stats["runs"], stats["run_slots"], stats["memory_slots"]), (0, 0, 0), "no runs after the compaction")
    check(sorted(n for n in os.listdir(paged) if n.startswith("dsadb.run")), [], "the runs' files went")
    compare(w, r, "the writer after the compaction")
    for reader, rows, probe in pinned:
        check(reader.execute(ALL), rows, "a reader kept open across merges and a compaction")
        check(reader.execute(PROBES[0]), probe, "its secondary probe")
        reader.close()
    for _ in range(12):
        apply((w, r), h.statements())
    check(settled(w)["flushes"] > 0, True, "runs again in the next generation")
    w.integrity_check()
    w.close()
    for mode in (dict(reader=True), dict(paged_write=True)):
        with dsadb.connect(live=str(paged), **mode) as c:
            c.execute("SET paged_secondary = on")
            compare(c, r, ("reopened", mode))
    r.close()


def kills(root):
    """A kill at each step of a flush (1 the run written, 2 the manifest
    published) and of a merge (3, 4): every commit survives, and the next
    writer removes the runs no manifest names."""
    for point in (1, 2, 3, 4):
        paged, shadow = root / ("kill%d" % point), root / ("kill%d_shadow" % point)
        seed(paged)
        seed(shadow, secondary=False)
        h = History(point)
        with writer(paged) as w, dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
            for i in range(8):
                apply((w, r), h.statements())
        statements = [h.statements() for _ in range(6)]
        pid = os.fork()
        if pid == 0:
            code = 3
            try:
                w = writer(paged)
                if point >= 3:
                    w.execute("SET paged_run_limit = 2")
                os.environ["DSADB_TEST_RUN_KILL"] = str(point)
                for sqls in statements:
                    apply((w,), sqls)
                    settled(w)
            except BaseException:
                code = 4
            os._exit(code)
        _, status = os.waitpid(pid, 0)
        check(os.WEXITSTATUS(status), 86, ("killed at", point))
        with dsadb.connect(live=str(paged), reader=True) as c:
            done = c.execute("SELECT COUNT(*) FROM t WHERE b LIKE 'v%'")
        # The child stopped inside a flush, after some commit: replay as
        # many statements on the copy as left their mark.
        with dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
            for sqls in statements:
                with dsadb.connect(live=str(paged), reader=True) as c:
                    if c.execute(ALL) == r.execute(ALL):
                        break
                apply((r,), sqls)
            with dsadb.connect(live=str(paged), reader=True) as c:
                compare(c, r, ("after the kill", point, done))
            with writer(paged) as w:
                compare(w, r, ("a writer after the kill", point))
                w.integrity_check()
                apply((w, r), h.statements())
                compare(w, r, ("a commit after the kill", point))
            runs = sorted(n for n in os.listdir(paged) if n.startswith("dsadb.run-"))
            manifest = (paged / "dsadb.runs").read_text().split("\n")[2:] if (paged / "dsadb.runs").exists() else []
            check(sorted("dsadb.run-" + n for n in manifest if n), runs, ("only the manifest's runs", point))


def opening(root):
    """The same history written with runs and without: a reader opened after
    it reads the runs and replays a few segments, or replays them all."""
    times = {}
    for runs in ("on", "off"):
        path = root / ("open_" + runs)
        seed(path, 60000)
        with writer(path) as w:
            w.execute("SET paged_runs = %s" % runs)
            h = History(5, 100000)
            for _ in range(40):
                apply((w,), h.statements())
            expected = w.execute(ALL)
        began = time.time()
        with dsadb.connect(live=str(path), reader=True) as c:
            times[runs] = time.time() - began
            check(c.execute(ALL), expected, ("opened", runs))
            stats = c.live_tail_stats
            check(stats["runs"] > 0, runs == "on", ("the reader's runs", runs, stats))
        # Under a small budget the runs' bitmaps and filters would take
        # too much: the reader replays instead, and holds what it would.
        with dsadb.connect(live=str(path), reader=True, memory_limit=4 << 20) as c:
            check(c.execute(ALL), expected, ("opened under 4 MiB", runs))
            check(c.memory_stats["peak"] < 4 << 20, True, ("within 4 MiB", runs))
    print("paged runs: a reader opened in %.1f ms with runs, %.1f ms replaying" %
          (times["on"] * 1000, times["off"] * 1000))


def race(root, seconds=4.0):
    """Readers open in a loop while the writer moves amounts between rows,
    flushing a run every few commits and merging them all past two: every
    reader opens and sees the total."""
    path = root / "race"
    n = 20000
    with dsadb.connect(live=str(path)) as db:
        db.execute("CREATE TABLE acct(k INT PRIMARY KEY, v INT)")
        db.execute("INSERT INTO acct SELECT value, 100 FROM generate_series(1, %d)" % n)
        db.vacuum_indexed()
    children = []
    for i in range(2):
        pid = os.fork()
        if pid == 0:
            failures = opens = 0
            most = 0
            end = time.time() + seconds
            while time.time() < end:
                try:
                    with dsadb.connect(live=str(path), reader=True) as r:
                        failures += r.execute("SELECT COUNT(*), SUM(v) FROM acct") != [(n, 100 * n)]
                        most = max(most, r.live_tail_stats["runs"] if r.live_tail_stats else 0)
                    opens += 1
                except dsadb.Error as e:
                    failures += "BUSY" not in str(e).upper()
            os._exit(0 if not failures and opens and most else 1)
        children.append(pid)
    rng = random.Random(9)
    w = dsadb.connect(live=str(path), paged_write=True)
    w.execute("SET paged_run_rows = 4096")
    w.execute("SET paged_run_limit = 2")
    w.execute("SET compact_ratio = 0")
    end = time.time() + seconds
    while time.time() < end:
        pairs = [(rng.randint(1, n), rng.randint(1, n)) for _ in range(300)]
        try:
            w.execute("BEGIN")
            for a, b in pairs:
                if a != b:
                    w.execute("UPDATE acct SET v = v - 1 WHERE k = %d" % a)
                    w.execute("UPDATE acct SET v = v + 1 WHERE k = %d" % b)
            w.execute("COMMIT")
        except dsadb.Error as e:
            if "BUSY" not in str(e).upper() and "captures" not in str(e):
                raise
            try:
                w.execute("ROLLBACK")
            except dsadb.Error:
                pass
    check(w.execute("SELECT COUNT(*), SUM(v) FROM acct"), [(n, 100 * n)], "the writer's total")
    stats = settled(w)
    check(stats["flushes"] > 2 and stats["merges"] > 0, True, ("flushed and merged", stats))
    w.close()
    for pid in children:
        _, status = os.waitpid(pid, 0)
        check(os.WEXITSTATUS(status), 0, "readers opened through flushes and merges")


def blocked(root):
    """A run stands only for writes to tables with a live index: after a
    schema change or a sequence's step since the base (a resident writer's),
    a paged writer writes none until a compaction makes a new base; a
    resident writer's writes to the indexed table are runs' like any."""
    path, shadow = root / "blocked", root / "blocked_shadow"
    seed(path)
    seed(shadow, secondary=False)
    h = History(21)
    with dsadb.connect(live=str(path), memory_limit=1 << 30) as db, \
            dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
        apply((db, r), h.statements())
    with writer(path) as w, dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
        for _ in range(12):
            apply((w, r), h.statements())
        check(settled(w)["flushes"] > 0, True, "runs after a resident writer's rows")
        compare(w, r, "runs over a resident writer's rows")
    for change in ("CREATE TABLE other(x INT PRIMARY KEY)", "CREATE SEQUENCE s", None):
        if change:
            with dsadb.connect(live=str(path), memory_limit=1 << 30) as db:
                db.execute(change)
                if "SEQUENCE" in change:
                    db.execute("SELECT nextval('s')")
        with writer(path) as w, dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
            for _ in range(12):
                apply((w, r), h.statements())
            flushes = settled(w)["flushes"]
            check(flushes == 0, change is not None, ("runs after", change, flushes))
            compare(w, r, ("after", change))
            if change:
                w.execute("VACUUM")
        with dsadb.connect(live=str(path), reader=True) as c, \
                dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
            compare(c, r, ("a reader after", change))
    with dsadb.connect(live=str(path)) as db:
        check(db.execute("SELECT nextval('s')"), [(2,)], "the sequence's state")


def failures(root):
    """A run's file, or the manifest's, blocked by a directory of its name:
    the flush fails, its changes stay in the tail, the commits stand and
    readers see them; unblocked, the next commit's flush writes them."""
    for blocker in ("dsadb.run-1", "dsadb.runs.new"):
        path, shadow = root / ("fail-" + blocker), root / ("fail-shadow-" + blocker)
        seed(path)
        seed(shadow, secondary=False)
        h = History(33)
        with writer(path) as w, dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
            (path / blocker).mkdir()
            for _ in range(10):
                apply((w, r), h.statements())
            check(settled(w)["flushes"], 0, ("no run past", blocker))
            check(sorted(n for n in os.listdir(path) if n.startswith("dsadb.run") and n != blocker), [],
                  ("nothing of the failed runs left", blocker))
            compare(w, r, ("the writer with its changes in the tail", blocker))
            with dsadb.connect(live=str(path), reader=True) as c:
                compare(c, r, ("a reader replaying them", blocker))
            (path / blocker).rmdir()
            apply((w, r), h.statements())
            check(settled(w)["flushes"], 1, ("then a run", blocker))
            compare(w, r, ("after the run", blocker))
        with dsadb.connect(live=str(path), reader=True) as c, \
                dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
            compare(c, r, ("a reader of the run", blocker))


def child_at_work(w, r, h, what, limit=60):
    """Commits until one forks a flush child, which stays at work."""
    for _ in range(limit):
        apply((w, r), h.statements())
        if w.live_tail_stats["flushing"]:
            return
    raise AssertionError(("no flush in the background", what, w.live_tail_stats))


def manifest(path, what):
    """The manifest lists its runs in the order of their numbers, and a
    reader opened now takes them all."""
    ids = [int(n) for n in (path / "dsadb.runs").read_text().split("\n")[2:] if n]
    check(ids, sorted(set(ids)), ("the manifest's numbers in order", what))
    with dsadb.connect(live=str(path), reader=True) as c:
        check(c.live_tail_stats["runs"], len(ids), ("a reader takes every run", what, ids))


def run_files(path):
    listed = set()
    if (path / "dsadb.runs").exists():
        listed = set((path / "dsadb.runs").read_text().split("\n")[2:]) - {""}
    files = set(n[len("dsadb.run-"):] for n in os.listdir(path) if n.startswith("dsadb.run-"))
    return files, listed


def background(root):
    """A flush in the background: the frozen changes read under the new
    ones while the child works, its failures given up, the writer closed,
    compacted and killed with a child at work, and the commit that forks
    not waiting for the run."""
    path, shadow = root / "bg", root / "bg_shadow"
    seed(path)
    seed(shadow, secondary=False)
    h = History(55)
    r = dsadb.connect(live=str(shadow), memory_limit=1 << 30)
    w = writer(path)
    w.execute("SET paged_run_rows = 12000")
    # A child at work over many commits: every read through the tails,
    # the writer's and new readers', against the copy.
    os.environ["DSADB_TEST_FLUSH_CHILD"] = "delay:400"
    busy = 0
    for i in range(36):
        apply((w, r), h.statements())
        busy += w.live_tail_stats["flushing"]
        compare(w, r, ("the writer with a child at work", i))
        if i % 6 == 5:
            with dsadb.connect(live=str(path), reader=True) as c:
                compare(c, r, ("a reader with a child at work", i))
    check(busy > 3, True, ("commits with a child at work", busy))
    stats = settled(w)
    check(stats["flushes"] > 0 and stats["failures"] == 0, True, ("runs from the children", stats))
    manifest(path, "the children's runs")
    # Merges due while a child works begin once its run is named, so the
    # merged run's number stays before the runs after it.
    w.execute("SET paged_run_limit = 3")
    w.execute("SET paged_merge_pace = 1")
    os.environ["DSADB_TEST_FLUSH_CHILD"] = "delay:150"
    merges = stats["merges"]
    for i in range(30):
        apply((w, r), h.statements())
        if i % 10 == 9:
            compare(w, r, ("merges with children at work", i))
    stats = settled(w)
    check(stats["merges"] > merges, True, ("merges with children at work", stats))
    manifest(path, "merges with children at work")
    compare(w, r, "after merges with children at work")
    w.execute("SET paged_run_limit = 16")
    w.execute("SET paged_merge_pace = 8")
    compare(w, r, "the writer after the children's runs")
    # A child that fails or dies: the run is given up, its file goes, the
    # frozen changes come back under the ones since, and the next flush
    # writes them.
    for how in ("fail", "die"):
        os.environ["DSADB_TEST_FLUSH_CHILD"] = how
        flushes, failures = stats["flushes"], stats["failures"]
        child_at_work(w, r, h, how)
        for i in range(4):
            apply((w, r), h.statements())
            compare(w, r, ("a child that fails", how, i))
        stats = settled(w)
        check((stats["flushes"], stats["failures"] > failures), (flushes, True), ("given up", how, stats))
        files, listed = run_files(path)
        check(files, listed, ("the given up run's file went", how))
        compare(w, r, ("the frozen changes came back", how))
        with dsadb.connect(live=str(path), reader=True) as c:
            compare(c, r, ("a reader replaying them", how))
        del os.environ["DSADB_TEST_FLUSH_CHILD"]
        apply((w, r), h.statements())
        stats = settled(w)
        check(stats["flushes"] > flushes, True, ("then a run of them", how, stats))
        compare(w, r, ("after their run", how))
    # The commit that forks does not wait for the run.
    os.environ["DSADB_TEST_FLUSH_CHILD"] = "delay:1500"
    slowest = 0.0
    for _ in range(60):
        sqls = h.statements()
        began = time.time()
        apply((w,), sqls)
        took = time.time() - began
        apply((r,), sqls)
        if w.live_tail_stats["flushing"]:
            slowest = took
            break
    check(0 < slowest < 1.0, True, ("the commit that forked waited for its child", slowest))
    # Closed with a child at work: the close waits for it and names its run.
    w.close()
    del os.environ["DSADB_TEST_FLUSH_CHILD"]
    files, listed = run_files(path)
    check(files, listed, "the close named the child's run")
    manifest(path, "after the close")
    with dsadb.connect(live=str(path), reader=True) as c:
        check(c.live_tail_stats["runs"] > 0, True, "a reader of the runs")
        compare(c, r, "a reader after the close")
    # Compacted with a child at work: the run first, then the new base.
    w = writer(path)
    w.execute("SET paged_run_rows = 12000")
    os.environ["DSADB_TEST_FLUSH_CHILD"] = "delay:300"
    child_at_work(w, r, h, "before VACUUM")
    w.execute("VACUUM")
    del os.environ["DSADB_TEST_FLUSH_CHILD"]
    stats = w.live_tail_stats
    check((stats["flushing"], stats["runs"], stats["memory_slots"]), (0, 0, 0), ("compacted", stats))
    check(sorted(n for n in os.listdir(path) if n.startswith("dsadb.run")), [], "no runs after the compaction")
    compare(w, r, "the writer after the compaction")
    w.integrity_check()
    w.close()
    r.close()
    # Killed with a child at work: the child goes with it, every commit
    # stands, and the next writer removes the run no manifest names.
    statements = [h.statements() for _ in range(40)]
    pid = os.fork()
    if pid == 0:
        code = 3
        try:
            w = writer(path)
            w.execute("SET paged_run_rows = 12000")
            os.environ["DSADB_TEST_FLUSH_CHILD"] = "delay:5000"
            for sqls in statements:
                apply((w,), sqls)
                if w.live_tail_stats["flushing"]:
                    os._exit(86)
        except BaseException:
            code = 4
        os._exit(code)
    _, status = os.waitpid(pid, 0)
    check(os.WEXITSTATUS(status), 86, "killed with a child at work")
    with dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
        for sqls in statements:
            with dsadb.connect(live=str(path), reader=True) as c:
                if c.execute(ALL) == r.execute(ALL):
                    break
            apply((r,), sqls)
        with dsadb.connect(live=str(path), reader=True) as c:
            compare(c, r, "a reader after the kill")
        files, listed = run_files(path)
        check(len(files - listed), 1, ("the child's unnamed run", files, listed))
        with writer(path) as w:
            compare(w, r, "a writer after the kill")
            files, listed = run_files(path)
            check(files, listed, "the next writer removed it")
            apply((w, r), h.statements())
            compare(w, r, "a commit after the kill")
            w.integrity_check()


def budget(root):
    """Statements cached until the budget is spent: one that then runs out
    of memory comes undone (its slots' versions in the runs need no new
    entry), the module lets its cache go and runs it again, and the writer
    matches its copy."""
    path, shadow = root / "budget", root / "budget_shadow"
    seed(path)
    seed(shadow, secondary=False)
    rng = random.Random(77)
    with writer(path, memory_limit=24 << 20) as w, dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
        for i in range(120):
            keys = ",".join(str(rng.randint(1, 30000)) for _ in range(700))
            apply((w, r), ["UPDATE t SET a = a + 1, b = 'budget %d' WHERE k IN (%s)" % (i, keys)])
        stats = settled(w)
        check(stats["flushes"] > 0, True, ("runs under a small budget", stats))
        compare(w, r, "the writer after statements that ran out of memory")
        w.integrity_check()


def paced(root):
    """A merge spread over commits (paged_merge_pace): readers opened while
    it runs see every commit, its unfinished file is no manifest's, a writer
    closed in the middle removes it, and the next one merges again."""
    path, shadow = root / "paced", root / "paced_shadow"
    seed(path)
    seed(shadow, secondary=False)
    h = History(44)
    with dsadb.connect(live=str(shadow), memory_limit=1 << 30) as r:
        w = writer(path)
        w.execute("SET paged_merge_pace = 1")
        for _ in range(200):
            apply((w, r), h.statements())
            if settled(w)["merging"]:
                break
        check(w.live_tail_stats["merging"], 1, "a merge over commits")
        with dsadb.connect(live=str(path), reader=True) as c:
            compare(c, r, "a reader during the merge")
        listed = set((path / "dsadb.runs").read_text().split("\n")[2:]) - {""}
        files = set(n[len("dsadb.run-"):] for n in os.listdir(path) if n.startswith("dsadb.run-"))
        check(len(files - listed), 1, ("the merge's unfinished run, no manifest's", files, listed))
        w.close()
        files = set(n[len("dsadb.run-"):] for n in os.listdir(path) if n.startswith("dsadb.run-"))
        check(files, listed, "closed in the middle, the writer removes it")
        w = writer(path)
        w.execute("SET paged_merge_pace = 1")
        for _ in range(60):
            apply((w, r), h.statements())
        check(settled(w)["merges"] > 0, True, ("merged by the next writer", w.live_tail_stats))
        compare(w, r, "after the merges")
        manifest(path, "after the paced merges")
        w.close()
        with dsadb.connect(live=str(path), reader=True) as c:
            compare(c, r, "a reader after the merges")


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    background(root)
    budget(root)
    paced(root)
    failures(root)
    blocked(root)
    race(root)
    histories(root)
    kills(root)
    opening(root)
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    MODE[0] = "off"
    budget(root)
    paced(root)
    failures(root)
    histories(root)
    kills(root)
print("paged runs: %d checks passed" % CHECKS[0])
