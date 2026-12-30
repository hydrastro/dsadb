"""Filtered scans: a WHERE (or a joined left input's filter) that must
pass a comparison of a column with an INTEGER parameter or literal lets
the scan skip the rows that comparison rejects; a WHERE with subqueries
tests its other conjuncts first; AND and OR stop before a subquery once
the other side decides. Random tables with NULLs, deleted and updated
rows, BIGINT, DOUBLE and text columns and INTEGER extremes are queried
with random predicates (COUNT(*), rows, aggregates, GROUP BY, inner,
comma and LEFT joins, EXISTS, IN and scalar subqueries), each statement
run with several parameter sets, and compared with SQLite."""
import glob
import importlib.util
import os
import random
import sqlite3
import sys


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 300

EXTREMES = [2147483647, -2147483648, 2147483646, -2147483647, 0, 1, -1]
OPS = ["=", "<>", "<", "<=", ">", ">="]
checks = 0
rows_compared = 0


def norm(value):
    if isinstance(value, bool):
        return int(value)
    if isinstance(value, float) and value == int(value) and abs(value) < 2 ** 53:
        return int(value)
    return value


def key(row):
    return tuple((v is None, v if v is not None else 0) for v in row)


def compare(db, lite, sql, args, ordered):
    global checks, rows_compared
    got = [tuple(norm(v) for v in row) for row in db.execute(sql, args)]
    want = [tuple(norm(v) for v in row) for row in lite.execute(sql, args).fetchall()]
    if not ordered:
        got.sort(key=key)
        want.sort(key=key)
    assert got == want, (sql, args, got[:8], want[:8])
    checks += 1
    rows_compared += len(got)


def build(rng):
    db = dsadb.connect()
    lite = sqlite3.connect(":memory:")
    ddl = ["CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, e INTEGER, "
           "c BIGINT, d DOUBLE PRECISION, s VARCHAR(8))",
           "CREATE TABLE u (id INTEGER PRIMARY KEY, k INTEGER, v INTEGER)"]
    for sql in ddl:
        db.execute(sql)
        lite.execute(sql)
    n = rng.randint(0, 700)
    span = rng.choice([3, 10, 50, 400])
    rows = []
    for i in range(n):
        a = None if rng.random() < 0.1 else rng.randint(-span, span)
        b = None if rng.random() < 0.1 else rng.randint(0, 60)
        e = rng.choice(EXTREMES) if rng.random() < 0.3 else (None if rng.random() < 0.1 else rng.randint(-5, 5))
        c = None if rng.random() < 0.2 else rng.choice([rng.randint(-10, 10), rng.randint(-2 ** 40, 2 ** 40)])
        d = None if rng.random() < 0.2 else rng.randint(-20, 20) / 4.0
        s = None if rng.random() < 0.2 else rng.choice(["a", "b", "x", "xy", "", "zz"])
        rows.append((i * rng.choice([1, 1, 3]) + 1, a, b, e, c, d, s))
    seen = set()
    rows = [r for r in rows if not (r[0] in seen or seen.add(r[0]))]
    for row in rows:
        db.execute("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?, ?)", row)
    lite.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?, ?)", rows)
    us = [(i, rng.randint(-span, span) if rng.random() > 0.1 else None, rng.randint(0, 9))
          for i in range(rng.randint(0, 80))]
    for row in us:
        db.execute("INSERT INTO u VALUES (?, ?, ?)", row)
    lite.executemany("INSERT INTO u VALUES (?, ?, ?)", us)
    # Holes and rows written after the load.
    for _ in range(rng.randint(0, 4)):
        sql, args = rng.choice([
            ("DELETE FROM t WHERE a = ?", (rng.randint(-span, span),)),
            ("DELETE FROM t WHERE id % ? = 0", (rng.randint(2, 9),)),
            ("UPDATE t SET a = ? WHERE b = ?", (rng.randint(-span, span), rng.randint(0, 60))),
            ("UPDATE t SET a = NULL WHERE b < ?", (rng.randint(0, 10),)),
            ("UPDATE t SET e = ? WHERE id % 7 = 0", (rng.choice(EXTREMES),)),
            ("DELETE FROM u WHERE v = ?", (rng.randint(0, 9),)),
        ])
        db.execute(sql, args)
        lite.execute(sql, args)
    return db, lite, span


def constant(rng, span, column):
    if column == "e":
        return rng.choice(EXTREMES + [3, -4])
    if column == "c":
        return rng.choice([0, 5, -3, 2 ** 35, -2 ** 35])
    if column == "d":
        return rng.choice([0, 1, -2, 3])
    if column == "b":
        return rng.randint(-2, 62)
    return rng.randint(-span - 1, span + 1)


def leaf(rng, span, args, alias="t", subqueries=True):
    kind = rng.random()
    column = rng.choice(["a", "a", "b", "e", "c", "d"])
    ref = "%s.%s" % (alias, column)
    if kind < 0.45:
        op = rng.choice(OPS)
        value = constant(rng, span, column)
        if rng.random() < 0.6:
            args.append(value)
            value = "?"
        else:
            value = str(value) if value >= 0 else "(%d)" % value
        return "%s %s %s" % (ref, op, value) if rng.random() < 0.7 else "%s %s %s" % (value, op, ref)
    if kind < 0.55:
        low, high = sorted([constant(rng, span, column), constant(rng, span, column)])
        if rng.random() < 0.15:
            low, high = high, low
        args.extend([low, high])
        return "%s BETWEEN ? AND ?" % ref
    if kind < 0.62:
        return "%s.%s IS %sNULL" % (alias, rng.choice(["a", "s", "d"]), rng.choice(["", "NOT "]))
    if kind < 0.7:
        args.append(rng.choice(["a", "b", "x", "y", ""]))
        return "%s.s %s ?" % (alias, rng.choice(["=", "<", ">=", "<>"]))
    if kind < 0.76:
        return "(%s.a + %s.b) %% 3 = %d" % (alias, alias, rng.randint(0, 2))
    if kind < 0.82:
        return "(%s OR %s)" % (leaf(rng, span, args, alias, subqueries), leaf(rng, span, args, alias, subqueries))
    if kind < 0.86:
        return "NOT (%s)" % leaf(rng, span, args, alias, subqueries)
    if kind < 0.9:
        # A literal pattern filters each table before the joins.
        pattern = rng.choice(["x%", "%y", "%", "a", "_", "z_", "%x%", ""])
        return "%s.s %sLIKE '%s'" % (alias, rng.choice(["", "NOT "]), pattern)
    if not subqueries:
        return "%s.b < %d" % (alias, rng.randint(0, 60))
    shape = rng.randint(0, 4)
    if shape == 0:
        return "EXISTS (SELECT 1 FROM u WHERE u.id = %s.b AND u.k = %s.a)" % (alias, alias)
    if shape == 1:
        return "NOT EXISTS (SELECT 1 FROM u WHERE u.k = %s.a)" % alias
    if shape == 2:
        args.append(rng.randint(0, 9))
        return "%s.a IN (SELECT k FROM u WHERE v > ?)" % alias
    if shape == 3:
        args.append(rng.randint(0, 9))
        return "(SELECT MAX(v) FROM u WHERE u.k = %s.a) > ?" % alias
    return "%s.b = (SELECT COUNT(*) FROM u WHERE u.v = %s.b %% 10)" % (alias, alias)


def predicate(rng, span, alias="t", subqueries=True):
    """The predicate's SQL and a function giving its arguments for a run:
    the same shape with fresh constants each time."""
    seed = rng.random()

    def make(run):
        r = random.Random(seed)
        args = []
        parts = [leaf(r, span, args, alias, subqueries) for _ in range(r.randint(1, 4))]
        sql = " AND ".join(parts)
        if run and args:
            r2 = random.Random(seed * 7 + run)
            args = [a if not isinstance(a, int) else
                    (a + r2.randint(-2, 2) if abs(a) < 2 ** 30 else a) for a in args]
        return sql, args
    return make


def check_round(seed):
    rng = random.Random(seed)
    db, lite, span = build(rng)
    for _ in range(6):
        make = predicate(rng, span)
        where, _ = make(0)
        plain = predicate(rng, span, subqueries=False)
        plain_where, _ = plain(0)
        statements = [
            ("SELECT COUNT(*) FROM t WHERE %s", make, True),
            ("SELECT id FROM t WHERE %s ORDER BY id", make, True),
            ("SELECT id, a, s FROM t WHERE %s", make, False),
            ("SELECT COUNT(*), SUM(a), MIN(b), MAX(e), MAX(c) FROM t WHERE %s", make, True),
            ("SELECT a, COUNT(*), MAX(b) FROM t WHERE %s GROUP BY a", make, False),
            ("SELECT COUNT(*) FROM t JOIN u ON u.id = t.b WHERE %s", plain, True),
            ("SELECT t.id, u.v FROM t JOIN u ON u.k = t.a WHERE %s", plain, False),
            ("SELECT COUNT(*) FROM t, u WHERE u.k = t.a AND %s", plain, True),
            ("SELECT t.id, u.id FROM t LEFT JOIN u ON u.id = t.b WHERE %s", plain, False),
            ("SELECT COUNT(*) FROM t WHERE %s AND EXISTS (SELECT 1 FROM u WHERE u.id = t.b AND u.v > t.a)",
             make, True),
            # Subqueries beside joins: an uncorrelated IN filters its table
            # before them, the others after.
            ("SELECT COUNT(*) FROM t JOIN u ON u.id = t.b WHERE %s", make, True),
            ("SELECT t.id, u.k FROM t, u WHERE u.k = t.a AND %s", make, False),
        ]
        for template, maker, ordered in statements:
            for run in range(3):
                sql, args = maker(run)
                compare(db, lite, template % sql, tuple(args), ordered)
    # Rows a rolled-back transaction removed come back.
    db.execute("BEGIN")
    db.execute("DELETE FROM t WHERE b < 30")
    sql, args = predicate(rng, span, subqueries=False)(0)
    got = db.execute("SELECT COUNT(*) FROM t WHERE b < 30 AND %s" % sql, tuple(args))
    assert got == [(0,)], got
    db.execute("ROLLBACK")
    compare(db, lite, "SELECT COUNT(*) FROM t WHERE %s" % sql, tuple(args), True)


def rules():
    """Plans and a few exact answers."""
    global checks
    db = dsadb.connect()
    db.execute("CREATE TABLE r (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER)")
    db.execute("INSERT INTO r SELECT n, n % 10, n % 7 FROM GENERATE_SERIES(1, 1000) AS g(n)")
    cases = [
        ("SELECT COUNT(*) FROM r WHERE a = ?", (3,), [(100,)]),
        ("SELECT COUNT(*) FROM r WHERE ? = a", (3,), [(100,)]),
        ("SELECT COUNT(*) FROM r WHERE a <> 3", (), [(900,)]),
        ("SELECT COUNT(*) FROM r WHERE a < ?", (-2147483648,), [(0,)]),
        ("SELECT COUNT(*) FROM r WHERE a > ?", (2147483647,), [(0,)]),
        ("SELECT COUNT(*) FROM r WHERE a BETWEEN ? AND ?", (5, 4), [(0,)]),
        ("SELECT COUNT(*) FROM r WHERE a BETWEEN ? AND ?", (4, 5), [(200,)]),
        ("SELECT COUNT(*) FROM r WHERE a = ? AND b = ?", (3, 2), [(14,)]),
        ("SELECT SUM(b) FROM r WHERE a >= 9", (), [(sum(n % 7 for n in range(1, 1001) if n % 10 >= 9),)]),
        ("SELECT COUNT(*) FROM r WHERE a = 1 AND EXISTS (SELECT 1 FROM r AS q WHERE q.id = r.id + 1)", (),
         [(100,)]),
        # The subquery would fail on every row; the other conjunct rejects them all first.
        ("SELECT COUNT(*) FROM r WHERE a = 11 AND (SELECT 1 / (q.b - q.b) FROM r AS q WHERE q.id = r.id) = 1",
         (), [(0,)]),
        ("SELECT COUNT(*) FROM r WHERE a = 1 OR (SELECT 1 / 0 FROM r AS q WHERE q.id = r.id) = 1", (), None),
        ("SELECT COUNT(*) FROM r WHERE a >= 0 OR (SELECT 1 / 0 FROM r AS q WHERE q.id = r.id) = 1", (),
         [(1000,)]),
    ]
    for sql, args, want in cases:
        if want is None:
            try:
                db.execute(sql, args)
            except dsadb.Error as error:
                assert error.sqlstate == "22012", (sql, error.sqlstate)
                checks += 1
                continue
            raise AssertionError("no error: " + sql)
        got = db.execute(sql, args)
        assert got == want, (sql, args, got, want)
        checks += 1
    # A prepared statement keeps its plan and takes new parameters.
    for value, want in [(3, 100), (10, 0), (0, 100), (-1, 0)]:
        got = db.execute("SELECT COUNT(*) FROM r WHERE a = ?", (value,))
        assert got == [(want,)], (value, got)
        checks += 1
    # Rows the scan skipped are not skipped once written to pass.
    db.execute("UPDATE r SET a = 42 WHERE id <= 5")
    assert db.execute("SELECT id FROM r WHERE a = ? ORDER BY id", (42,)) == [(i,) for i in range(1, 6)]
    db.execute("DELETE FROM r WHERE id = 3")
    assert db.execute("SELECT COUNT(*) FROM r WHERE a = 42") == [(4,)]
    checks += 2


def main():
    rules()
    for seed in range(ROUNDS):
        check_round(seed)
    print("filtered scans: %d rows compared with SQLite, %d checks" % (rows_compared, checks))


main()
