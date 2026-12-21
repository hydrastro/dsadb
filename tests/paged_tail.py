"""The change tail of a paged table on pages (paged_tail_rows), against a
resident copy.

With paged_tail_rows at its least (4096), random histories of UPDATEs
(keys moved and swapped included), DELETEs and INSERTs over a paged
table with a secondary index keep moving the tail's changed slots and
keys to the private B+ trees. Inside and outside transactions, across
savepoints and rollbacks, the paged table answers as the resident copy
does: whole tables, point lookups, ranges, ascending and descending
ordered reads with LIMIT, MIN and MAX, secondary equalities, ranges and
IN lists (which the tail's codes keep on the index however long the
tail), and integrity checks. Readers
that replay the same log under a 4 MiB budget, which moves the tail to
pages as it replays, answer the same; the whole tail in memory would
not fit that budget.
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
ROWS = 60000
ALL = "SELECT * FROM t ORDER BY k"
SCHEMA = ("CREATE TABLE t(k INT PRIMARY KEY, a INT, b TEXT)", "CREATE INDEX t_a ON t(a)")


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


def seed(path, settings=()):
    with dsadb.connect(live=str(path), memory_limit=256 << 20) as db:
        for sql in settings:
            db.execute(sql)
        for sql in SCHEMA:
            db.execute(sql)
        db.execute("INSERT INTO t SELECT value * 2, value %% 101, 'row ' || CAST(value AS TEXT) "
                   "FROM generate_series(1, %d)" % ROWS)
        db.vacuum_indexed()


def statement(rng, fresh):
    r = rng.random()
    low = rng.randint(1, ROWS * 2)
    span = rng.choice([10, 300, 3000, 9000])
    where = rng.choice(["k BETWEEN %d AND %d" % (low, low + span), "a = %d" % rng.randint(0, 100),
                        "k %% %d = %d" % (rng.randint(3, 9), rng.randint(0, 2))])
    if r < 0.35:
        return "UPDATE t SET a = a + %d, b = b || 'u' WHERE %s" % (rng.randint(1, 3), where)
    if r < 0.45:
        # Odd keys are free: a moved key lands on one.
        return "UPDATE t SET k = k + 1 WHERE k %% 2 = 0 AND k BETWEEN %d AND %d" % (low, low + rng.choice([5, 50, 500]))
    if r < 0.5:
        return "UPDATE t SET k = k - 1 WHERE k %% 2 = 1 AND k BETWEEN %d AND %d" % (low, low + rng.choice([5, 50]))
    if r < 0.55:
        # A swap inside one statement.
        x = rng.randint(1, ROWS) * 2
        return "UPDATE t SET k = CASE k WHEN %d THEN %d ELSE %d END WHERE k IN (%d, %d)" % (x, x + 2, x, x, x + 2)
    if r < 0.75:
        return "DELETE FROM t WHERE %s" % where
    start = fresh[0]
    fresh[0] += 2 * 400
    return ("INSERT INTO t SELECT %d + value * 2, value %% 7, 'new' FROM generate_series(1, %d)"
            % (start, rng.choice([1, 50, 400])))


def probes(rng):
    k = rng.randint(0, ROWS * 2 + 2000)
    return ["SELECT * FROM t WHERE k = %d" % k,
            "SELECT k, a FROM t WHERE k >= %d ORDER BY k LIMIT 7" % k,
            "SELECT k, a FROM t WHERE k <= %d ORDER BY k DESC LIMIT 7" % k,
            "SELECT COUNT(*), SUM(a) FROM t WHERE k BETWEEN %d AND %d" % (k, k + 777),
            "SELECT MIN(k), MAX(k), COUNT(*) FROM t",
            "SELECT k FROM t WHERE a = %d ORDER BY k" % rng.randint(0, 100),
            "SELECT k, a FROM t WHERE a BETWEEN %d AND %d ORDER BY k" % (k % 97, k % 97 + rng.randint(0, 3)),
            "SELECT COUNT(*), SUM(k) FROM t WHERE a IN (%d, %d, %d)" % (k % 7, k % 31, k % 101)]


def compare(p, r, rng, context):
    for sql in probes(rng):
        check(p.execute(sql), r.execute(sql), (context, sql))


def history(root):
    rng = random.Random(77)
    paged, shadow = root / "paged", root / "shadow"
    seed(paged, ("SET paged_secondary = on",))
    seed(shadow)
    fresh = [ROWS * 2 + 10]
    seen = {}
    moves = [0]
    codes = {}
    for epoch in range(5):
        with dsadb.connect(live=str(paged), paged_write=True, memory_limit=64 << 20) as p, \
                dsadb.connect(live=str(shadow), memory_limit=256 << 20) as r:
            p.execute("SET paged_secondary = on")
            p.execute("SET paged_tail_rows = 4096")
            # The tail grows across the epochs, in memory and on private
            # pages: no online compaction and no durable runs.
            p.execute("SET compact_ratio = 0")
            p.execute("SET paged_runs = off")
            explicit = epoch % 2 == 1
            if explicit:
                for c in (p, r):
                    c.execute("BEGIN")
            for j in range(40):
                if explicit and j == 12:
                    for c in (p, r):
                        c.execute("SAVEPOINT s")
                if explicit and j == 28:
                    for c in (p, r):
                        c.execute("ROLLBACK TO s")
                sql = statement(rng, fresh)
                got, want = outcome(p, sql), outcome(r, sql)
                check(got, want, sql)
                seen[got] = seen.get(got, 0) + 1
                if j % 8 == 7:
                    compare(p, r, rng, (epoch, j))
            if explicit:
                for c in (p, r):
                    c.execute("COMMIT" if epoch != 3 else "ROLLBACK")
            check(p.execute(ALL), r.execute(ALL), ("epoch", epoch))
            compare(p, r, rng, ("epoch end", epoch))
            p.integrity_check()
            stats = p.live_tail_stats
            moves[0] = max(moves[0], stats["moves"])
            assert stats["memory_slots"] <= 4096 + 9000 + 400, stats
            # The tail's codes keep the secondary probe however long the
            # tail.
            plan = "\n".join(str(row[0]) for row in p.execute("EXPLAIN SELECT k FROM t WHERE a = 5"))
            assert "SECONDARY KEY" in plan and not stats["codes_dropped"], (stats, plan)
            codes[True] = codes.get(True, 0) + 1
            CHECKS[0] += 1
    assert seen.get("done", 0) > 120, seen
    assert moves[0] > 3, moves
    assert codes.get(True), codes
    CHECKS[0] += 1
    return paged, shadow, seen


def readers(paged, shadow):
    """Replaying under 4 MiB moves the tail to pages as it goes."""
    rng = random.Random(5)
    with dsadb.connect(live=str(paged), reader=True, memory_limit=4 << 20) as p, \
            dsadb.connect(live=str(shadow), reader=True, memory_limit=256 << 20) as r:
        p.execute("SET paged_secondary = on")    # A reader takes SET.
        for _ in range(6):
            compare(p, r, rng, "small reader")
        check(p.execute("SELECT COUNT(*), SUM(a), MIN(k), MAX(k) FROM t"),
              r.execute("SELECT COUNT(*), SUM(a), MIN(k), MAX(k) FROM t"), "small reader totals")
        used = p.memory_stats["used"]
        assert used < 4 << 20, used
        stats = p.live_tail_stats
        assert stats["moves"] > 0 and stats["page_slots"] > 20000 and stats["page_keys"] > 5000, stats
        # The secondary keys moved to pages too, and still keep the probe.
        assert stats["codes"] > 10000 and not stats["codes_dropped"], stats
        plan = "\n".join(str(row[0]) for row in p.execute("EXPLAIN SELECT k FROM t WHERE a = 5"))
        assert "SECONDARY KEY" in plan, plan
        CHECKS[0] += 3
    with dsadb.connect(live=str(paged), reader=True, memory_limit=256 << 20) as big:
        check(big.execute(ALL), r_all(shadow), "roomy reader")
        roomy = big.memory_stats["used"]
    assert roomy > 4 << 20, roomy
    CHECKS[0] += 1
    return used, roomy


def r_all(shadow):
    with dsadb.connect(live=str(shadow), reader=True, memory_limit=256 << 20) as r:
        return r.execute(ALL)


with tempfile.TemporaryDirectory() as work:
    paged, shadow, seen = history(Path(work))
    used, roomy = readers(paged, shadow)
print("paged tail on pages: %d checks passed (%d statements done; a reader holds %d KiB, %d KiB with the tail "
      "in memory)" % (CHECKS[0], seen.get("done", 0), used >> 10, roomy >> 10))
