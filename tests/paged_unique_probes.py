"""The paged writer's UNIQUE checks through postings (paged_unique_probes)
against its scan and a resident copy.

Three copies of one table with UNIQUE keys on BIGINT, TEXT, TIMESTAMP
(NULLS NOT DISTINCT), DOUBLE and INTEGER columns take the same random
statements: a paged writer checking new values through the columns'
postings, a paged writer reading every row, and a resident database.
Values are drawn from small sets crowded with ones that share a posting
code (BIGINTs past 2^40 a few apart, timestamps within one second,
DOUBLEs within 2^-20), so violations are frequent and codes collide.
Inserts of several rows, moves, swaps and cycles of values between rows,
deletes followed by reinserting the value, savepoints and rollback must
give the same outcome (done, or 23505) and the same rows everywhere.
Composite keys get postings on their first column: a composite index
and two composite UNIQUE keys (one NULLS NOT DISTINCT) take the same
random statements, and reads on the first column use the postings.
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
ROWS = 1500


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


BIG = [2 ** 40 + d for d in (0, 1, 3, 2 ** 17, 2 ** 18 + 5)] + [-2 ** 50 - d for d in (0, 7, 2 ** 28)] + [0, 1, -1]
TEXT = ["a", "b", "ab", "ab ", "", "x" * 30, "\u00e9", "B"]
TIMES = ["2024-05-06 07:08:%02d.%06d" % (s, m) for s in (9, 10) for m in (0, 1, 999999)] + ["2099-12-31 23:59:59"]
DOUBLES = [1.0, 1.0 + 2 ** -30, 1.0 + 2 ** -21, -1.0, 0.0, -0.0, 2.5, 1e300]
INTS = list(range(-4, 5))
COLUMNS = ("a", "b", "c", "d", "e")


def literal(column, value):
    if value is None:
        return "NULL"
    if column == "a":
        return str(value)
    if column == "b":
        return "'%s'" % value
    if column == "c":
        return "TIMESTAMP '%s'" % value
    if column == "d":
        return "CAST('%r' AS DOUBLE PRECISION)" % value
    return str(value)


def pick(rng, column, fresh):
    """A value of the column's small set, now and then NULL or new."""
    r = rng.random()
    if r < 0.07:
        return None
    if r < 0.3:
        fresh[0] += 1
        n = fresh[0]
        return {"a": 3 * 2 ** 40 + n * 7, "b": "new%d" % n, "c": "2030-01-01 00:00:00.%06d" % n,
                "d": 1000.0 + n / 8, "e": 1000 + n}[column]
    return rng.choice({"a": BIG, "b": TEXT, "c": TIMES, "d": DOUBLES, "e": INTS}[column])


SCHEMA = ("CREATE TABLE t(k INT PRIMARY KEY, a BIGINT UNIQUE, b TEXT UNIQUE, "
          "c TIMESTAMP UNIQUE NULLS NOT DISTINCT, d DOUBLE PRECISION UNIQUE, e INT, w INT)",
          "CREATE UNIQUE INDEX t_e ON t(e)", "CREATE INDEX t_w ON t(w)")


def seed(path, settings):
    with dsadb.connect(live=str(path)) as db:
        for sql in settings:
            db.execute(sql)
        for sql in SCHEMA:
            db.execute(sql)
        # Most rows hold NULLs or values far from the drawn ones, so the
        # postings must find the few that matter among many.
        db.execute("INSERT INTO t SELECT value, CAST(value AS BIGINT) * 1000003, 'r' || CAST(value AS TEXT), "
                   "TIMESTAMP '2001-01-01 00:00:00' + value * INTERVAL '1' MINUTE, value + 0.5, NULL, value %% 13 "
                   "FROM generate_series(1, %d)" % ROWS)
        db.execute("INSERT INTO t VALUES(%d, %s, 'a', TIMESTAMP '%s', 1.0, 0, 1)" % (ROWS + 1, BIG[0], TIMES[0]))
        db.vacuum_indexed()


def current(db, column, key):
    rows = db.execute("SELECT %s FROM t WHERE k = %d" % (column, key))
    return rows[0][0] if rows else None


def statement(rng, keys, fresh, shadow):
    r = rng.random()
    column = rng.choice(COLUMNS)
    if r < 0.3:
        rows = []
        for _ in range(rng.choice((1, 1, 2, 3))):
            keys[0] += 1
            rows.append("(%d, %s, %d)" % (keys[0], ", ".join(literal(c, pick(rng, c, fresh)) for c in COLUMNS),
                                          rng.randint(0, 12)))
        return "INSERT INTO t VALUES %s" % ", ".join(rows)
    if r < 0.6:
        return "UPDATE t SET %s = %s WHERE k = %d" % (column, literal(column, pick(rng, column, fresh)),
                                                      rng.randint(1, keys[0]))
    if r < 0.7:
        # A swap, or with a third row a cycle: legal however the values
        # move, as each row's value goes to another.
        ks = [rng.randint(1, keys[0]) for _ in range(rng.choice((2, 3)))]
        values = [current(shadow, column, k) for k in ks]
        if column == "c":
            values = [None if v is None else v.replace("T", " ") for v in values]
        cases = " ".join("WHEN k = %d THEN %s" % (k, literal(column, values[(i + 1) % len(ks)]))
                         for i, k in enumerate(ks))
        return "UPDATE t SET %s = CASE %s END WHERE k IN (%s)" % (column, cases, ", ".join(map(str, ks)))
    if r < 0.75:
        x = rng.randint(1, keys[0])
        return "UPDATE t SET %s = %s WHERE k BETWEEN %d AND %d" % (
            column, literal(column, pick(rng, column, fresh)), x, x + rng.randint(0, 3))
    if r < 0.9:
        return "DELETE FROM t WHERE k = %d" % rng.randint(1, keys[0])
    return "DELETE FROM t WHERE w = %d AND k > %d" % (rng.randint(0, 12), keys[0] - 40)


ALL = "SELECT * FROM t ORDER BY k"


def history(root):
    rng = random.Random(2468)
    probed, scanned, shadow = root / "probed", root / "scanned", root / "shadow"
    seed(probed, ("SET paged_secondary = on",))
    seed(scanned, ("SET paged_secondary = on",))
    seed(shadow, ())
    # A new row's five keys: a few pages through the postings, every
    # data page by the scan.
    reads = {}
    for path, probes in ((probed, "on"), (scanned, "off")):
        with dsadb.connect(live=str(path), paged_write=True) as db:
            db.execute("SET paged_secondary = on")
            db.execute("SET paged_unique_probes = %s" % probes)
            before = db.indexed_stats["data_reads"]
            db.execute("BEGIN")
            db.execute("INSERT INTO t VALUES(99999, 5, 'zz', TIMESTAMP '2050-01-01', 7.25, 77, 1)")
            db.execute("ROLLBACK")
            reads[probes] = db.indexed_stats["data_reads"] - before
    assert reads["on"] <= 2 < 10 < reads["off"], reads
    keys, fresh = [ROWS + 1], [0]
    outcomes = {}
    for epoch in range(6):
        with dsadb.connect(live=str(probed), paged_write=True) as p, \
                dsadb.connect(live=str(scanned), paged_write=True) as q, \
                dsadb.connect(live=str(shadow)) as r:
            copies = (p, q, r)
            p.execute("SET paged_secondary = on")
            q.execute("SET paged_secondary = on")
            q.execute("SET paged_unique_probes = off")
            explicit = epoch % 2 == 0
            if explicit:
                for c in copies:
                    c.execute("BEGIN")
            for j in range(150):
                if explicit and j == 50:
                    for c in copies:
                        c.execute("SAVEPOINT s")
                if explicit and j == 100:
                    for c in copies:
                        c.execute("ROLLBACK TO s")
                sql = statement(rng, keys, fresh, r)
                got = []
                for c in copies:
                    try:
                        c.execute(sql)
                        got.append("done")
                    except dsadb.Error as e:
                        got.append(e.sqlstate if e.status == "CONSTRAINT" else e.status)
                check(got[0], got[2], sql)
                check(got[1], got[2], sql)
                outcomes[got[2]] = outcomes.get(got[2], 0) + 1
                if j % 25 == 24:
                    want = r.execute(ALL)
                    check(p.execute(ALL), want, (epoch, j))
                    check(q.execute(ALL), want, (epoch, j))
            if explicit:
                for c in copies:
                    c.execute("COMMIT")
            want = r.execute(ALL)
            check(p.execute(ALL), want, ("epoch", epoch))
            check(q.execute(ALL), want, ("epoch", epoch))
            p.integrity_check()
    assert outcomes.get("23505", 0) > 100 and outcomes.get("done", 0) > 300, outcomes
    with dsadb.connect(live=str(probed), reader=True) as p, dsadb.connect(live=str(shadow)) as r:
        check(p.execute(ALL), r.execute(ALL), "reopened")
    return outcomes


M_SCHEMA = ("CREATE TABLE m(k INT PRIMARY KEY, a INT, b TEXT, c TIMESTAMP, d BIGINT, w INT, "
            "UNIQUE (b, d), UNIQUE NULLS NOT DISTINCT (c, a))",
            "CREATE INDEX m_ab ON m(a, b)")
M_VALUES = {"a": list(range(-3, 4)), "b": ["p", "q", "pq", ""], "c": TIMES[:4], "d": BIG[:4]}
M_COLUMNS = ("a", "b", "c", "d")


def m_literal(column, value):
    return literal({"a": "e", "b": "b", "c": "c", "d": "a"}[column], value)


def m_pick(rng, column):
    return None if rng.random() < 0.1 else rng.choice(M_VALUES[column])


def m_statement(rng, keys, shadow):
    r = rng.random()
    column = rng.choice(M_COLUMNS)
    if r < 0.35:
        rows = []
        for _ in range(rng.choice((1, 2))):
            keys[0] += 1
            rows.append("(%d, %s, %d)" % (keys[0], ", ".join(m_literal(c, m_pick(rng, c)) for c in M_COLUMNS),
                                          rng.randint(0, 9)))
        return "INSERT INTO m VALUES %s" % ", ".join(rows)
    if r < 0.7:
        return "UPDATE m SET %s = %s WHERE k = %d" % (column, m_literal(column, m_pick(rng, column)),
                                                      rng.randint(1, keys[0]))
    if r < 0.85:
        ks = [rng.randint(1, keys[0]) for _ in range(rng.choice((2, 3)))]
        rows = [shadow.execute("SELECT %s FROM m WHERE k = %d" % (column, k)) for k in ks]
        values = [row[0][0] if row else None for row in rows]
        if column == "c":
            values = [None if v is None else v.replace("T", " ") for v in values]
        cases = " ".join("WHEN k = %d THEN %s" % (k, m_literal(column, values[(i + 1) % len(ks)]))
                         for i, k in enumerate(ks))
        return "UPDATE m SET %s = CASE %s END WHERE k IN (%s)" % (column, cases, ", ".join(map(str, ks)))
    return "DELETE FROM m WHERE k = %d" % rng.randint(1, keys[0])


def composite(root):
    rng = random.Random(1357)
    paths = [root / name for name in ("m_probed", "m_scanned", "m_shadow")]
    for i, path in enumerate(paths):
        with dsadb.connect(live=str(path)) as db:
            if i < 2:
                db.execute("SET paged_secondary = on")
            for sql in M_SCHEMA:
                db.execute(sql)
            db.execute("INSERT INTO m SELECT value, value %% 50, 'r' || CAST(value AS TEXT), "
                       "TIMESTAMP '2001-01-01 00:00:00' + value * INTERVAL '1' MINUTE, value, value %% 10 "
                       "FROM generate_series(1, %d)" % ROWS)
            db.vacuum_indexed()
    reads = {}
    for path, probes in ((paths[0], "on"), (paths[1], "off")):
        with dsadb.connect(live=str(path), paged_write=True) as db:
            db.execute("SET paged_secondary = on")
            db.execute("SET paged_unique_probes = %s" % probes)
            before = db.indexed_stats["data_reads"]
            db.execute("BEGIN")
            db.execute("INSERT INTO m VALUES(99999, 7, 'zz', TIMESTAMP '2050-01-01', 5, 1)")
            db.execute("ROLLBACK")
            reads[probes] = db.indexed_stats["data_reads"] - before
    assert reads["on"] <= 2 < 10 < reads["off"], reads
    keys = [ROWS]
    outcomes = {}
    reads = ("SELECT k FROM m WHERE a = 2", "SELECT k FROM m WHERE a BETWEEN -1 AND 1",
             "SELECT k FROM m WHERE a IN (0, 3) AND b = 'p'", "SELECT k FROM m WHERE b = 'q'",
             "SELECT k FROM m WHERE c = TIMESTAMP '%s' AND a = 1" % TIMES[0])
    for epoch in range(4):
        with dsadb.connect(live=str(paths[0]), paged_write=True) as p, \
                dsadb.connect(live=str(paths[1]), paged_write=True) as q, \
                dsadb.connect(live=str(paths[2])) as r:
            copies = (p, q, r)
            p.execute("SET paged_secondary = on")
            q.execute("SET paged_secondary = on")
            q.execute("SET paged_unique_probes = off")
            if epoch == 0:
                for sql in reads:
                    check(" ".join(row[0] for row in p.execute("EXPLAIN " + sql)).count("SECONDARY KEY") > 0,
                          True, ("composite first column", sql))
            if epoch % 2:
                for c in copies:
                    c.execute("BEGIN")
            for j in range(120):
                if epoch % 2 and j == 60:
                    for c in copies:
                        c.execute("SAVEPOINT s")
                if epoch % 2 and j == 100:
                    for c in copies:
                        c.execute("ROLLBACK TO s")
                sql = m_statement(rng, keys, r)
                got = []
                for c in copies:
                    try:
                        c.execute(sql)
                        got.append("done")
                    except dsadb.Error as e:
                        got.append(e.sqlstate if e.status == "CONSTRAINT" else e.status)
                check(got[0], got[2], sql)
                check(got[1], got[2], sql)
                outcomes[got[2]] = outcomes.get(got[2], 0) + 1
                if j % 30 == 29:
                    for sql in reads + ("SELECT * FROM m ORDER BY k",):
                        want = sorted(r.execute(sql))
                        check(sorted(p.execute(sql)), want, (epoch, j, sql))
                        check(sorted(q.execute(sql)), want, (epoch, j, sql))
            if epoch % 2:
                for c in copies:
                    c.execute("COMMIT")
            p.integrity_check()
    assert outcomes.get("23505", 0) > 40 and outcomes.get("done", 0) > 150, outcomes
    with dsadb.connect(live=str(paths[0]), reader=True) as p, dsadb.connect(live=str(paths[2])) as r:
        p.execute("SELECT set_config('paged_secondary', 'on', false)")
        for sql in reads + ("SELECT * FROM m ORDER BY k",):
            check(sorted(p.execute(sql)), sorted(r.execute(sql)), ("reopened", sql))
    return outcomes


with tempfile.TemporaryDirectory() as work:
    seen = history(Path(work))
    more = composite(Path(work))
    for outcome, count in more.items():
        seen[outcome] = seen.get(outcome, 0) + count
print("paged UNIQUE probes: %d checks passed (%d done, %d violations)" %
      (CHECKS[0], seen.get("done", 0), seen.get("23505", 0)))
