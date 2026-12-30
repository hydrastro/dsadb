#!/usr/bin/env python3
"""Latency paths of 0.86.0 against sqlite3 and against the interpreter.

* Filters that are conjunctions of INTEGER comparisons skip the expression
  interpreter (db_test). Random conjunctions with literals, parameters and
  NULLs must select the rows SQLite selects, in SELECT, UPDATE and DELETE,
  and must agree with the same predicate forced through the interpreter
  when operands are not INTEGERs.
* A single INTEGER aggregate over one resident table reads candidate slots
  directly, also under WHERE, key ranges, point lookups and probe lists.
* Sorting moves pointers to wide records instead of the records.
* Paged readers keep decoded blocks: key lookups and repeated whole-table
  scans must return what a resident copy returns, under generous and tight
  memory limits, for sorted and unsorted blocks and for live edits.
* Single-row INSERTs into plain tables take a short path that joins
  consecutive rows to one journal change: random interleavings of
  INSERT, UPDATE, DELETE, SAVEPOINT, ROLLBACK TO and transaction ends
  must leave the rows SQLite leaves, with the same errors refused, and
  constraints added after an INSERT was prepared must still hold.
* Later latency paths (0.99.2): comparisons of INTEGER arithmetic on
  leaves, single-operation computed values, INTEGER hash-join tables (with
  probes of other types, NULL keys and duplicate chains), joins that skip
  re-checking an INTEGER key equality, and the slot heap of top-N queries,
  whose ties leave in arrival order like the full sort's.

Usage: fast_paths.py LIBDSADB.so DSADB_MODULE.so DSADB_CLI
"""
import importlib.util
import os
import random
import sqlite3
import subprocess
import sys
import tempfile

ROWS = 900
COLUMNS = ("id", "a", "b", "c")


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def value(rng, nulls=True):
    if nulls and rng.random() < 0.15:
        return None
    return rng.randint(-40, 40)


def term(rng):
    """One comparison: DSADB spelling and parameters, SQLite spelling and parameters."""
    col = rng.choice(COLUMNS)
    kind = rng.randrange(7)
    ours = []

    def operand():
        if rng.random() < 0.5:
            v = value(rng)
            ours.append(v)
            return "?", [v]
        v = value(rng, nulls=rng.random() < 0.1)
        return ("NULL" if v is None else str(v)), []

    if kind == 0:
        op = rng.choice(["=", "<>", "<", "<=", ">", ">="])
        x, _ = operand()
        return f"{col} {op} {x}", ours, f"{col} {op} {x}", ours
    if kind == 1:
        op = rng.choice(["=", "<", ">="])
        x, _ = operand()
        return f"{x} {op} {col}", ours, f"{x} {op} {col}", ours
    if kind == 2:
        lo, _ = operand()
        hi, _ = operand()
        return f"{col} BETWEEN {lo} AND {hi}", ours, f"{col} BETWEEN {lo} AND {hi}", ours
    if kind == 3:
        lo, p = operand()
        hi, q = operand()
        # SQLite has no SYMMETRIC: either order may hold; NULL bounds stay unknown.
        return (f"{col} BETWEEN SYMMETRIC {lo} AND {hi}", ours,
                f"(({col} BETWEEN {lo} AND {hi}) OR ({col} BETWEEN {hi} AND {lo}))", p + q + q + p)
    if kind == 4:
        return f"{col} IS NULL", [], f"{col} IS NULL", []
    if kind == 5:
        return f"{col} IS NOT NULL", [], f"{col} IS NOT NULL", []
    x, _ = operand()
    return f"{col} != {x}", ours, f"{col} != {x}", ours


def predicate(rng):
    """(dsadb sql, dsadb params, sqlite sql, sqlite params) of a conjunction."""
    terms = [term(rng) for _ in range(rng.randint(1, 6))]
    return (" AND ".join(t[0] for t in terms), [v for t in terms for v in t[1]],
            " AND ".join(t[2] for t in terms), [v for t in terms for v in t[3]])


def fill(execute, rng, rows=ROWS):
    execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c INTEGER, s TEXT)")
    data = [(i, value(rng), value(rng), value(rng), None if i % 7 == 0 else "s%04d" % (i * 37 % 1000))
            for i in range(1, rows + 1)]
    for row in data:
        execute("INSERT INTO t VALUES (?, ?, ?, ?, ?)", row)
    return data


def sqlite_db(rng_seed):
    oracle = sqlite3.connect(":memory:")
    fill(lambda q, p=(): oracle.execute(q, p).fetchall(), random.Random(rng_seed))
    return oracle


def filters(dsadb, rng):
    db = dsadb.connect()
    fill(db.execute, random.Random(5))
    oracle = sqlite_db(5)
    checked = 0
    for _ in range(1500):
        ours, params, theirs, oparams = predicate(rng)
        got = db.execute(f"SELECT id FROM t WHERE {ours} ORDER BY id", params)
        want = oracle.execute(f"SELECT id FROM t WHERE {theirs} ORDER BY id", oparams).fetchall()
        assert got == want, (ours, params, got[:5], want[:5])
        # The same predicate through the interpreter.
        forced = db.execute(f"SELECT id FROM t WHERE CASE WHEN {ours} THEN TRUE ELSE FALSE END ORDER BY id", params)
        assert forced == got, ours
        # Aggregates: the direct loop (one INTEGER aggregate) and the general one.
        for agg in ("COUNT(*)", "COUNT(a)", "SUM(b)", "MIN(c)", "MAX(a)"):
            got = db.execute(f"SELECT {agg} FROM t WHERE {ours}", params)
            want = oracle.execute(f"SELECT {agg} FROM t WHERE {theirs}", oparams).fetchall()
            assert got == want, (agg, ours, got, want)
        got = db.execute(f"SELECT COUNT(*), SUM(a), MIN(b), MAX(c) FROM t WHERE {ours}", params)
        want = oracle.execute(f"SELECT COUNT(*), SUM(a), MIN(b), MAX(c) FROM t WHERE {theirs}", oparams).fetchall()
        assert got == want, ours
        checked += 8
    # Key ranges, point lookups and membership probes feed the direct loop.
    for _ in range(600):
        ours, params, theirs, oparams = predicate(rng)
        lo = rng.randint(-5, ROWS + 5)
        hi = lo + rng.randint(-3, 80)
        for access, args in [("id BETWEEN ? AND ?", [lo, hi]), ("id = ?", [lo]),
                             ("id IN (?, ?, ?)", [lo, hi, lo + 7]), ("id >= ? AND id < ?", [lo, hi]),
                             ("id BETWEEN ? AND ?", [None, hi])]:
            for agg in ("COUNT(*)", "SUM(a)", "MIN(id)", "MAX(b)"):
                for extra, extra_o in [("", ""), (" AND " + ours, " AND " + theirs)]:
                    p = args + (params if extra else [])
                    po = args + (oparams if extra else [])
                    got = db.execute(f"SELECT {agg} FROM t WHERE {access}{extra}", p)
                    want = oracle.execute(f"SELECT {agg} FROM t WHERE {access}{extra_o}", po).fetchall()
                    assert got == want, (access, extra, p, got, want)
                    checked += 1
    # Non-INTEGER operands leave the fast path; the interpreter decides.
    for literal in ("2.5", "-1.0", "3000000000", "CAST(4 AS BIGINT)", "CAST(3 AS DECIMAL(5,2))",
                    "4e0"):
        for op in ("=", "<", ">=", "<>"):
            sql = f"SELECT id FROM t WHERE a {op} {literal} AND b IS NOT NULL ORDER BY id"
            got = db.execute(sql)
            forced = db.execute(sql.replace("WHERE ", "WHERE CASE WHEN ").replace(" ORDER", " THEN TRUE ELSE FALSE END ORDER"))
            assert got == forced, sql
            checked += 1
    # A BETWEEN whose bounds differ in type, and IS DISTINCT FROM.
    for lo, hi in ((1, 2.5), (-3.5, 9), (1, 3000000000), (-3000000000, 4), (0, None)):
        for sym in ("", " SYMMETRIC"):
            for extra in ("", " AND a > -20"):
                sql = f"SELECT id FROM t WHERE c BETWEEN{sym} ? AND ?{extra} ORDER BY id"
                got = db.execute(sql, (lo, hi))
                forced = db.execute(sql.replace("WHERE ", "WHERE CASE WHEN ").replace(" ORDER", " THEN TRUE ELSE FALSE END ORDER"),
                                    (lo, hi))
                assert got == forced, (sql, lo, hi)
                if hi is not None:
                    sql = f"SELECT id FROM t WHERE c BETWEEN{sym} {lo} AND {hi}{extra} ORDER BY id"
                    forced = db.execute(sql.replace("WHERE ", "WHERE CASE WHEN ").replace(" ORDER", " THEN TRUE ELSE FALSE END ORDER"))
                    assert db.execute(sql) == forced, sql
                checked += 2
    for op in ("IS DISTINCT FROM", "IS NOT DISTINCT FROM"):
        sql = f"SELECT id FROM t WHERE a {op} b ORDER BY id"
        want = oracle.execute(sql.replace(op, "IS NOT" if "NOT" not in op else "IS")).fetchall()
        assert db.execute(sql) == want, op
        checked += 1
    for bound in (2.5, 3000000000, -7, None):
        got = db.execute("SELECT id FROM t WHERE a < ? AND c BETWEEN ? AND 30 ORDER BY id", (bound, bound))
        forced = db.execute("SELECT id FROM t WHERE CASE WHEN a < ? AND c BETWEEN ? AND 30 THEN TRUE ELSE FALSE END ORDER BY id",
                            (bound, bound))
        assert got == forced, bound
        checked += 1
    # Other single aggregates keep the general loop: ordered-set ones without
    # an argument and those over expressions or other types.
    values = sorted(v for (v,) in oracle.execute("SELECT c FROM t WHERE c IS NOT NULL").fetchall())
    best = max(set(values), key=lambda v: (values.count(v), -v))
    assert db.execute("SELECT MODE() WITHIN GROUP (ORDER BY c) FROM t") == [(best,)]
    for sql, oracle_sql in [
        ("SELECT MODE() WITHIN GROUP (ORDER BY a) FROM t WHERE id > 3 AND a IS NOT NULL", None),
        ("SELECT PERCENTILE_DISC(0.5) WITHIN GROUP (ORDER BY b) FROM t WHERE b IS NOT NULL", None),
        ("SELECT SUM(a + 1) FROM t WHERE a > 0", "SELECT SUM(a + 1) FROM t WHERE a > 0"),
        ("SELECT MAX(s) FROM t WHERE id < 400", "SELECT MAX(s) FROM t WHERE id < 400"),
        ("SELECT COUNT(DISTINCT a) FROM t WHERE b > 0", "SELECT COUNT(DISTINCT a) FROM t WHERE b > 0"),
        ("SELECT COUNT(*) FILTER (WHERE a > 0) FROM t WHERE b > 0",
         "SELECT SUM(a > 0) FROM t WHERE b > 0"),
    ]:
        got = db.execute(sql)
        if oracle_sql:
            assert got == oracle.execute(oracle_sql).fetchall(), sql
        else:
            values = sorted(v for (v,) in oracle.execute(
                "SELECT a FROM t WHERE id > 3 AND a IS NOT NULL" if "MODE" in sql else
                "SELECT b FROM t WHERE b IS NOT NULL").fetchall())
            if "MODE" in sql:
                best = max(set(values), key=lambda v: (values.count(v), -v))
                assert got == [(best,)], (sql, got, best)
            else:
                assert got == [(values[(len(values) + 1) // 2 - 1],)], (sql, got)
        checked += 1
    # Errors in a WHERE still surface from the direct aggregate loop.
    try:
        db.execute("SELECT COUNT(*) FROM t WHERE 10 / (a - a) > 0 AND a IS NOT NULL")
        raise AssertionError("division by zero passed")
    except dsadb.Error as e:
        assert e.code == -6, e
    # ROW_ID() inside a WHERE reads the current slot's ID.
    got = db.execute("SELECT COUNT(*), SUM(a) FROM t WHERE ROW_ID() BETWEEN 10 AND 20")
    assert got == oracle.execute("SELECT COUNT(*), SUM(a) FROM t WHERE rowid BETWEEN 10 AND 20").fetchall()
    assert db.execute("SELECT SUM(a) FROM t WHERE ROW_ID() < 50 AND a > 0") == \
        oracle.execute("SELECT SUM(a) FROM t WHERE rowid < 50 AND a > 0").fetchall()
    # Five or more comparisons exceed the recognizer; the interpreter runs them.
    wide = "a > -30 AND a < 30 AND b > -30 AND b < 30 AND c <> 0 AND id > 3"
    assert db.execute(f"SELECT id FROM t WHERE {wide} ORDER BY id") == \
        oracle.execute(f"SELECT id FROM t WHERE {wide} ORDER BY id").fetchall()
    db.close()
    return checked


def mutations(dsadb, rng):
    checked = 0
    for round_ in range(40):
        db = dsadb.connect()
        oracle = sqlite3.connect(":memory:")
        seed = 100 + round_
        fill(db.execute, random.Random(seed), 300)
        fill(lambda q, p=(): oracle.execute(q, p).fetchall(), random.Random(seed), 300)
        for _ in range(12):
            ours, params, theirs, oparams = predicate(rng)
            if rng.random() < 0.5:
                delta = rng.randint(-3, 3)
                db.execute(f"UPDATE t SET a = b, b = c + {delta} WHERE {ours}", params)
                n = db.changes
                cur = oracle.execute(f"UPDATE t SET a = b, b = c + {delta} WHERE {theirs}", oparams)
            else:
                db.execute(f"DELETE FROM t WHERE {ours}", params)
                n = db.changes
                cur = oracle.execute(f"DELETE FROM t WHERE {theirs}", oparams)
            assert n == cur.rowcount, (ours, n, cur.rowcount)
            assert db.execute("SELECT * FROM t ORDER BY id") == \
                oracle.execute("SELECT * FROM t ORDER BY id").fetchall(), ours
            checked += 1
        db.close()
    return checked


def sorting(dsadb, rng):
    checked = 0
    for limit in (None, 4096):
        db = dsadb.connect(sort_memory=limit) if limit else dsadb.connect()
        oracle = sqlite3.connect(":memory:")
        schema = "CREATE TABLE w (id INTEGER PRIMARY KEY, k INTEGER, t1 TEXT, t2 TEXT, n INTEGER)"
        db.execute(schema)
        oracle.execute(schema)
        for i in range(1, 1500):
            row = (i, rng.randint(0, 30) if rng.random() > 0.1 else None,
                   rng.choice(["x", "y", "zz", None, "long " * rng.randint(1, 5)]),
                   "%05d" % rng.randint(0, 99999), rng.randint(-5, 5))
            db.execute("INSERT INTO w VALUES (?, ?, ?, ?, ?)", row)
            oracle.execute("INSERT INTO w VALUES (?, ?, ?, ?, ?)", row)
        queries = [
            "SELECT id, k, t1, t2 FROM w ORDER BY k, t2, id",
            "SELECT id, t1 FROM w ORDER BY t1 DESC, id",
            "SELECT k, COUNT(*), SUM(n), MIN(t2), MAX(t1) FROM w GROUP BY k ORDER BY k",
            "SELECT t1, COUNT(*) FROM w GROUP BY t1 ORDER BY t1",
            "SELECT DISTINCT k FROM w ORDER BY k",
            "SELECT DISTINCT t1, n FROM w ORDER BY t1, n",
            "SELECT id FROM w ORDER BY n DESC, k, id LIMIT 25 OFFSET 3",
            "SELECT COUNT(DISTINCT t2), COUNT(DISTINCT k), SUM(DISTINCT n) FROM w",
            "SELECT k, COUNT(DISTINCT n) FROM w GROUP BY k ORDER BY k",
        ]
        for sql in queries:
            got = db.execute(sql)
            want = oracle.execute(sql).fetchall()
            assert got == want, (limit, sql, got[:4], want[:4])
            checked += 1
        # INTEGER keys at the extremes, NULLs either side, and more keys
        # than one radix sort takes.
        cols = ", ".join(f"c{i} INTEGER" for i in range(10))
        db.execute(f"CREATE TABLE e (id INTEGER PRIMARY KEY, {cols})")
        oracle.execute(f"CREATE TABLE e (id INTEGER PRIMARY KEY, {cols})")
        pool = [-2147483648, 2147483647, -2147483647, 2147483646, 0, 1, -1, None]
        for i in range(1, 400):
            row = (i,) + tuple(rng.choice(pool) for _ in range(10))
            db.execute("INSERT INTO e VALUES (" + ", ".join("?" * 11) + ")", row)
            oracle.execute("INSERT INTO e VALUES (" + ", ".join("?" * 11) + ")", row)
        every = ", ".join(f"c{i}" for i in range(10))
        for sql in [
            "SELECT id, c0 FROM e ORDER BY c0 NULLS LAST, id",
            "SELECT id, c0 FROM e ORDER BY c0 DESC NULLS FIRST, id",
            "SELECT id, c1 FROM e ORDER BY c1 DESC, id DESC",
            "SELECT id FROM e ORDER BY c2 NULLS FIRST, c3 DESC NULLS LAST, id",
            f"SELECT id FROM e ORDER BY {every}, id",
            f"SELECT DISTINCT {every} FROM e ORDER BY {every}",
            "SELECT DISTINCT c0, c1 FROM e ORDER BY c0 DESC NULLS LAST, c1 NULLS FIRST",
            "SELECT c4, COUNT(*), MIN(c5), MAX(c6) FROM e GROUP BY c4 ORDER BY c4 NULLS LAST",
            "SELECT c4, c7, COUNT(*) FROM e GROUP BY c4, c7 ORDER BY c4 DESC, c7",
        ]:
            got = db.execute(sql)
            want = oracle.execute(sql).fetchall()
            assert got == want, (limit, sql, got[:4], want[:4])
            checked += 1
        db.close()
    return checked


def arithmetic_term(rng):
    """A comparison of INTEGER arithmetic on leaves, in both spellings."""
    cols = COLUMNS

    def side():
        kind = rng.randrange(4)
        x = rng.choice(cols)
        if kind == 0:
            return x
        if kind == 1:
            return str(rng.randint(-9, 9))
        y = rng.choice(cols + (str(rng.choice([-3, -2, 2, 3, 7])),))
        op = rng.choice(["+", "-", "*"])
        if kind == 3:
            # Literal divisors only: SQLite answers NULL where SQL raises.
            return f"{x} {rng.choice(['/', '%'])} {rng.choice([-3, -2, 2, 3, 7])}"
        return f"{x} {op} {y}"

    left, right = side(), side()
    op = rng.choice(["=", "<>", "<", "<=", ">", ">="])
    sql = f"{left} {op} {right}"
    if rng.random() < 0.2:
        sql = f"NOT ({sql})"
    return sql


def latency_paths(dsadb, rng):
    checked = 0
    db = dsadb.connect()
    fill(db.execute, random.Random(11))
    oracle = sqlite_db(11)
    # Comparisons of INTEGER arithmetic, alone and combined.
    for _ in range(1500):
        terms = [arithmetic_term(rng) for _ in range(rng.randint(1, 3))]
        joiner = rng.choice([" AND ", " OR "])
        pred = joiner.join(terms)
        got = db.execute(f"SELECT id FROM t WHERE {pred} ORDER BY id")
        want = oracle.execute(f"SELECT id FROM t WHERE {pred} ORDER BY id").fetchall()
        assert got == want, (pred, got[:5], want[:5])
        forced = db.execute(f"SELECT id FROM t WHERE CASE WHEN {pred} THEN TRUE ELSE FALSE END ORDER BY id")
        assert forced == got, pred
        got = db.execute(f"SELECT COUNT(*), SUM(a) FROM t WHERE {pred}")
        assert got == oracle.execute(f"SELECT COUNT(*), SUM(a) FROM t WHERE {pred}").fetchall(), pred
        checked += 3
    # One aggregate of an INTEGER expression folds without the operator
    # pipeline: CASE, COALESCE, NULLIF and arithmetic, under filters.
    exprs = ["a * 3 + b - 7", "COALESCE(NULLIF(a % 4, 0), 100)", "NULLIF(a, b)", "NULLIF(c, 0) + 1",
             "CASE WHEN a % 3 = 0 THEN 1 WHEN a % 3 = 1 THEN b ELSE NULL END", "COALESCE(a, b, c, 0) * 2",
             "a - b", "CASE a WHEN 1 THEN 10 WHEN 2 THEN 20 ELSE c END"]
    for expr in exprs:
        for agg in ("SUM", "MIN", "MAX", "COUNT"):
            for where, params in (("", []), (" WHERE a > ?", [rng.randint(-10, 10)]),
                                  (" WHERE id BETWEEN ? AND ?", [100, 300]), (" WHERE id = ?", [7])):
                sql = f"SELECT {agg}({expr}) FROM t{where}"
                got = db.execute(sql, params)
                want = oracle.execute(sql, params).fetchall()
                assert got == want, (sql, params, got, want)
                checked += 1
        got = db.execute(f"SELECT AVG({expr}) FROM t")[0][0]
        want = oracle.execute(f"SELECT AVG({expr}) FROM t").fetchone()[0]
        assert (got is None) == (want is None) and (got is None or abs(float(got) - want) < 1e-6 * max(1, abs(want))), \
            (expr, got, want)
        checked += 1
    # Computed values of one operation, with NULLs and parameters.
    for expr in ("a + b", "a - 3", "b * c", "a / 3", "c % 2", "7 - a", "a * ?", "? + b"):
        p = [rng.randint(-4, 4)] if "?" in expr else []
        got = db.execute(f"SELECT id, {expr} FROM t ORDER BY id", p)
        assert got == oracle.execute(f"SELECT id, {expr} FROM t ORDER BY id", p).fetchall(), expr
        checked += 1
    # Errors and values outside INTEGER leave the fast paths to the interpreter.
    for sql in ("SELECT COUNT(*) FROM t WHERE a / (b - b) = 1 AND b IS NOT NULL",
                "SELECT COUNT(*) FROM t WHERE a % (c - c) = 0 AND c IS NOT NULL"):
        try:
            db.execute(sql)
            raise AssertionError("division by zero passed: " + sql)
        except dsadb.Error as e:
            assert e.code == -6, (sql, e)
        checked += 1
    # One computed comparison tests inline: parameters on either side, and
    # divisors the interpreter must refuse.
    for sql, params in [("SELECT COUNT(*) FROM t WHERE a % ? = ?", [rng.choice([2, 3, -3, 7]), rng.randint(-2, 2)]),
                        ("SELECT COUNT(*) FROM t WHERE ? = b % 5", [rng.randint(-4, 4)]),
                        ("SELECT COUNT(*) FROM t WHERE ? - a > c", [rng.randint(-40, 40)]),
                        ("SELECT COUNT(*) FROM t WHERE a + ? <= ?", [rng.randint(-40, 40), rng.randint(-40, 40)]),
                        ("SELECT COUNT(*) FROM t WHERE c * b >= ?", [rng.randint(-400, 400)]),
                        ("SELECT COUNT(*) FROM t WHERE a / 7 < ?", [rng.randint(-5, 5)]),
                        ("SELECT COUNT(*) FROM t WHERE 50 / ? > a", [rng.choice([-7, -1, 1, 3])]),
                        ("SELECT COUNT(*) FROM t WHERE a % -1 = 0", [])]:
        got = db.execute(sql, params)
        want = oracle.execute(sql, params).fetchall()
        assert got == want, (sql, params, got, want)
        checked += 1
    for sql, params in [("SELECT COUNT(*) FROM t WHERE a % ? = 1", [0]), ("SELECT COUNT(*) FROM t WHERE b / ? > 1", [0]),
                        ("SELECT COUNT(*) FROM t WHERE c / 0 = 1", [])]:
        try:
            db.execute(sql, params)
            raise AssertionError("division by zero passed: " + sql)
        except dsadb.Error as e:
            assert e.code == -6, (sql, e)
        checked += 1
    db.execute("CREATE TABLE big (id INTEGER PRIMARY KEY, x INTEGER, y BIGINT)")
    db.execute("INSERT INTO big VALUES (1, 2147483647, 5), (2, -2147483648, 6), (3, 5, 3000000000)")
    try:
        db.execute("SELECT COUNT(*) FROM big WHERE x + x > 0")
        raise AssertionError("integer overflow passed")
    except dsadb.Error:
        pass
    assert db.execute("SELECT id FROM big WHERE x + y > 0 ORDER BY id") == [(1,), (3,)]
    assert db.execute("SELECT id FROM big WHERE y - x = 2999999995 ORDER BY id") == [(3,)]
    assert db.execute("SELECT id, x - 1 FROM big WHERE id = 1") == [(1, 2147483646)]
    checked += 4

    # Hash joins on INTEGER keys: duplicate chains, NULL keys, computed
    # keys, probes of other types, outer and semi joins.
    schema = ["CREATE TABLE p (id INTEGER PRIMARY KEY, k INTEGER, d DOUBLE PRECISION, n DECIMAL(6,1), s TEXT)",
              "CREATE TABLE q (id INTEGER PRIMARY KEY, k INTEGER, d DOUBLE PRECISION, s TEXT)"]
    for stmt in schema:
        db.execute(stmt)
        oracle.execute(stmt.replace("DOUBLE PRECISION", "REAL").replace("DECIMAL(6,1)", "REAL"))
    for i in range(1, 260):
        k = None if rng.random() < 0.1 else rng.randint(-15, 15)
        d = None if rng.random() < 0.1 else rng.choice([float(rng.randint(-15, 15)), rng.randint(-30, 30) / 2])
        n = None if rng.random() < 0.1 else rng.randint(-30, 30) / 2
        row = (i, k, d, n, rng.choice(["a", "b", "c ", None]))
        db.execute("INSERT INTO p VALUES (?, ?, ?, ?, ?)", row)
        oracle.execute("INSERT INTO p VALUES (?, ?, ?, ?, ?)", row)
    for i in range(1, 180):
        k = None if rng.random() < 0.1 else rng.randint(-15, 15)
        d = None if rng.random() < 0.1 else rng.choice([float(rng.randint(-15, 15)), rng.randint(-30, 30) / 2])
        row = (i, k, d, rng.choice(["a", "b", None]))
        db.execute("INSERT INTO q VALUES (?, ?, ?, ?)", row)
        oracle.execute("INSERT INTO q VALUES (?, ?, ?, ?)", row)
    joins = [
        "SELECT p.id, q.id FROM p JOIN q ON q.k = p.k ORDER BY 1, 2",
        "SELECT p.id, q.id FROM p JOIN q ON p.k = q.k ORDER BY 1, 2",
        "SELECT p.id, q.id FROM p JOIN q ON q.k = p.k + 1 ORDER BY 1, 2",
        "SELECT p.id, q.id FROM p JOIN q ON q.k = p.k * 2 ORDER BY 1, 2",
        "SELECT p.id, q.id FROM p JOIN q ON q.k = p.d ORDER BY 1, 2",
        "SELECT p.id, q.id FROM p JOIN q ON q.k = p.n ORDER BY 1, 2",
        "SELECT p.id, q.id FROM p JOIN q ON q.d = p.k ORDER BY 1, 2",
        "SELECT p.id, q.id FROM p JOIN q ON q.k = p.k AND q.s = p.s ORDER BY 1, 2",
        "SELECT p.id, q.id FROM p LEFT JOIN q ON q.k = p.k ORDER BY 1, 2",
        "SELECT p.id, q.id FROM p LEFT JOIN q ON q.k = p.d ORDER BY 1, 2",
        "SELECT COUNT(*) FROM p JOIN q ON q.k = p.k",
        "SELECT COUNT(*), SUM(q.id) FROM p JOIN q ON q.k = p.k - 2 WHERE p.id > 40",
        "SELECT p.id FROM p WHERE EXISTS (SELECT 1 FROM q WHERE q.k = p.k) ORDER BY 1",
        "SELECT p.id FROM p WHERE NOT EXISTS (SELECT 1 FROM q WHERE q.k = p.k) ORDER BY 1",
        "SELECT p.id FROM p WHERE EXISTS (SELECT 1 FROM q WHERE q.k = p.d) ORDER BY 1",
        "SELECT p.id FROM p WHERE p.k IN (SELECT k FROM q WHERE id < 50) ORDER BY 1",
        "SELECT a.id, b.id FROM p AS a JOIN p AS b ON b.id = a.k ORDER BY 1, 2",
    ]
    for sql in joins:
        got = db.execute(sql)
        want = oracle.execute(sql).fetchall()
        assert got == want, (sql, got[:6], want[:6])
        checked += 1
    # A probe of another type after INTEGER probes reuses the table.
    db.execute("CREATE TABLE r (id INTEGER PRIMARY KEY, v DOUBLE PRECISION)")
    oracle.execute("CREATE TABLE r (id INTEGER PRIMARY KEY, v REAL)")
    for i, v in enumerate([3.0, 4.0, 2.5, None, 7.0, -1.0, 4.0], 1):
        db.execute("INSERT INTO r VALUES (?, ?)", (i, v))
        oracle.execute("INSERT INTO r VALUES (?, ?)", (i, v))
    db.execute("CREATE TABLE ri (id INTEGER PRIMARY KEY, v INTEGER)")
    oracle.execute("CREATE TABLE ri (id INTEGER PRIMARY KEY, v INTEGER)")
    for i, v in enumerate([3, 4, 9, None, 7, -1, 4, 3], 1):
        db.execute("INSERT INTO ri VALUES (?, ?)", (i, v))
        oracle.execute("INSERT INTO ri VALUES (?, ?)", (i, v))
    db.execute("CREATE VIEW mixed AS SELECT id, CASE WHEN id % 2 = 0 THEN v ELSE v END AS v FROM r")
    for sql in ["SELECT r.id, q.id FROM r JOIN q ON q.k = r.v ORDER BY 1, 2",
                "SELECT ri.id, q.id FROM ri JOIN q ON q.k = ri.v ORDER BY 1, 2",
                "SELECT x.id, y.id FROM ri AS x JOIN r AS y ON y.v = x.v ORDER BY 1, 2",
                "SELECT x.id, y.id FROM r AS x JOIN ri AS y ON y.v = x.v ORDER BY 1, 2"]:
        assert db.execute(sql) == oracle.execute(sql).fetchall(), sql
        checked += 1

    # SUBSTRING, UPPER and LOWER compared with a leaf: ASCII text runs
    # directly, anything else (non-ASCII, padded CHAR, errors) through the
    # interpreter, which must agree.
    db.execute("CREATE TABLE words (id INTEGER PRIMARY KEY, w VARCHAR(12), c CHAR(6), n INTEGER)")
    oracle.execute("CREATE TABLE words (id INTEGER PRIMARY KEY, w TEXT, c TEXT, n INTEGER)")
    pool = ["abc", "ABC", "aBc", "", "x", "hello", "HeLLo", "ñandú", "Ünï", "ab", "zz top", None, "b12", "12"]
    for i in range(1, 160):
        row = (i, rng.choice(pool), rng.choice(["ab", "AB", "a", None]), rng.choice([None, -1, 0, 1, 2, 3, 6]))
        db.execute("INSERT INTO words VALUES (?, ?, ?, ?)", row)
        oracle.execute("INSERT INTO words VALUES (?, ?, ?, ?)", row)
    text_preds = []
    for _ in range(400):
        fn = rng.randrange(4)
        lit = rng.choice(pool[:-3] + ["", "B", "bc", "ELL", "ñ", "12"])
        lit_sql = "NULL" if lit is None else "'" + lit + "'"
        if fn == 0:
            start, count = rng.randint(1, 7), rng.randint(0, 5)
            expr = f"SUBSTRING(w FROM {start} FOR {count})"
            oexpr = f"substr(w, {start}, {count})"
        elif fn == 1:
            start = rng.randint(1, 7)
            expr = f"SUBSTR(w, {start})"
            oexpr = f"substr(w, {start})"
        else:
            name = "UPPER" if fn == 2 else "LOWER"
            expr = f"{name}(w)"
            oexpr = None if any(ord(ch) > 127 for ch in (lit or "")) else f"{name.lower()}(w)"
        op = rng.choice(["=", "<>"])
        pred = f"{expr} {op} {lit_sql}" if rng.random() < 0.5 else f"{lit_sql} {op} {expr}"
        opred = None if oexpr is None else pred.replace(expr, oexpr)
        text_preds.append((pred, opred))
    # Start positions before 1, parameters, a negative length (an error) and padded CHAR input.
    text_preds += [("SUBSTRING(w FROM 0 FOR 2) = 'a'", None), ("SUBSTRING(w FROM -3 FOR 5) = 'a'", None),
                   ("SUBSTRING(w FROM n FOR 2) = 'b'", None), ("SUBSTRING(w FROM 2 FOR n) = 'b'", None),
                   ("UPPER(c) = 'AB'", None), ("LOWER(c) <> 'ab'", None), ("SUBSTRING(c FROM 1 FOR 2) = 'ab'", None),
                   ("UPPER(w) = UPPER(c)", None), ("SUBSTRING(w FROM 2) = w", None)]
    for pred, opred in text_preds:
        sql = f"SELECT id FROM words WHERE {pred} ORDER BY id"
        try:
            got = db.execute(sql)
        except dsadb.Error as e:
            got = ("error", e.code)
        try:
            forced = db.execute(sql.replace("WHERE ", "WHERE CASE WHEN ").replace(" ORDER", " THEN TRUE ELSE FALSE END ORDER"))
        except dsadb.Error as e:
            forced = ("error", e.code)
        assert got == forced, (pred, got, forced)
        if opred and got and got[0] != "error":
            want = oracle.execute(f"SELECT id FROM words WHERE {opred} ORDER BY id").fetchall()
            assert got == want, (pred, got[:5], want[:5])
        checked += 1
    # LIKE with literal patterns (parsed once) and text equality, against
    # SQLite with case-sensitive LIKE and against the interpreter.
    oracle.execute("PRAGMA case_sensitive_like = ON")
    alphabet = ["a", "b", "%", "_", "ab", "%%", "B"]
    for _ in range(300):
        pattern = "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 4)))
        for sql in (f"SELECT id FROM words WHERE w LIKE '{pattern}' ORDER BY id",
                    f"SELECT id FROM words WHERE w NOT LIKE '{pattern}' ORDER BY id",
                    f"SELECT COUNT(*) FROM words WHERE w LIKE '{pattern}'"):
            got = db.execute(sql)
            want = oracle.execute(sql).fetchall()
            assert got == want, (sql, got[:5], want[:5])
            if "ORDER BY" in sql:
                forced = db.execute(sql.replace("WHERE ", "WHERE CASE WHEN ").replace(" ORDER", " THEN TRUE ELSE FALSE END ORDER"))
                assert forced == got, sql
            checked += 1
    for value in ("abc", "", "ab", "hello", "ñandú", None):
        for op in ("=", "<>"):
            sql = f"SELECT id FROM words WHERE w {op} ? ORDER BY id"
            assert db.execute(sql, (value,)) == oracle.execute(sql, (value,)).fetchall(), (op, value)
            checked += 1
    for pred in ("SUBSTRING(w FROM 1 FOR n) = 'a' AND n < 0", "w = 'abc' OR SUBSTRING(w FROM 1 FOR -1) = 'a'"):
        try:
            db.execute(f"SELECT COUNT(*) FROM words WHERE {pred}")
            raise AssertionError("negative SUBSTRING length passed: " + pred)
        except dsadb.Error:
            pass
        checked += 1
    got = db.execute("SELECT COUNT(*) FROM words WHERE SUBSTR(w, 2, 2) = ? AND UPPER(w) <> ?", ("bc", "ABC"))
    want = oracle.execute("SELECT COUNT(*) FROM words WHERE substr(w, 2, 2) = ? AND upper(w) <> ?", ("bc", "ABC")).fetchall()
    assert got == want, (got, want)
    checked += 1

    # Top-N: the slot heap against the full sort and against SQLite.
    rows = db.execute("SELECT id, a, s FROM t ORDER BY a NULLS FIRST")
    for _ in range(300):
        limit = rng.randint(1, 60)
        offset = rng.randint(0, 950)
        got = db.execute("SELECT id, a, s FROM t ORDER BY a NULLS FIRST LIMIT ? OFFSET ?", (limit, offset))
        assert got == rows[offset:offset + limit], (limit, offset)
        for sql in ["SELECT id, a FROM t ORDER BY a, id LIMIT ? OFFSET ?",
                    "SELECT id, b FROM t ORDER BY b DESC, id LIMIT ? OFFSET ?",
                    "SELECT id, a, c FROM t WHERE c > -20 ORDER BY a DESC, c, id LIMIT ? OFFSET ?",
                    "SELECT a, id FROM t WHERE b % 2 = 0 ORDER BY a, id DESC LIMIT ? OFFSET ?",
                    "SELECT id, s FROM t ORDER BY s, id LIMIT ? OFFSET ?",
                    "SELECT id, a + b FROM t ORDER BY a + b, id DESC LIMIT ? OFFSET ?"]:
            want = oracle.execute(sql.replace("ORDER BY a,", "ORDER BY a IS NOT NULL, a,")
                                  .replace("ORDER BY a DESC,", "ORDER BY a IS NULL, a DESC,")
                                  .replace("ORDER BY b DESC,", "ORDER BY b IS NULL, b DESC,")
                                  .replace("ORDER BY s,", "ORDER BY s IS NOT NULL, s,")
                                  .replace("ORDER BY a + b,", "ORDER BY a + b IS NOT NULL, a + b,"),
                                  (limit, offset)).fetchall()
            got = db.execute(sql, (limit, offset))
            assert got == want, (sql, limit, offset, got[:3], want[:3])
            checked += 1
    # Correlated and prepared top-N queries run many times.
    for sql in ["SELECT id, (SELECT b FROM t AS u WHERE u.a = t.a ORDER BY u.b DESC, u.id LIMIT 1) FROM t "
                "WHERE id < 200 ORDER BY id",
                "SELECT id, (SELECT s FROM t AS u WHERE u.b = t.c ORDER BY u.s, u.id LIMIT 1 OFFSET 1) FROM t "
                "WHERE id < 150 ORDER BY id"]:
        assert db.execute(sql) == oracle.execute(sql).fetchall(), sql
        checked += 1
    for k in (1, 3, 1, 8, 2):
        sql = "SELECT id FROM t WHERE a > ? ORDER BY b DESC, id LIMIT ?"
        assert db.execute(sql, (k - 20, k)) == oracle.execute(sql, (k - 20, k)).fetchall(), k
        checked += 1
    for sql in ["SELECT s, COUNT(*) FROM t GROUP BY s ORDER BY COUNT(*) DESC, s LIMIT 7 OFFSET 2",
                "SELECT s, MAX(a) FROM t GROUP BY s ORDER BY 2 DESC, 1 LIMIT 3",
                "SELECT a, COUNT(*) FROM t GROUP BY a ORDER BY 2 DESC, 1 LIMIT 5"]:
        # NULLs sort first ascending and last descending in both.
        want = oracle.execute(sql).fetchall()
        assert db.execute(sql) == want, sql
        checked += 1
    # IN over an uncorrelated query's INTEGERs: bits when the values span
    # few, a search otherwise. NULLs among them leave a miss unknown.
    for target in (db.execute, oracle.execute):
        target("CREATE TABLE v (k INTEGER, w INTEGER)")
    for _ in range(60):
        db.execute("DELETE FROM v")
        oracle.execute("DELETE FROM v")
        span = rng.choice([20, 100, 70000, 2 ** 31 - 1])
        rows = [(None if rng.random() < 0.05 else
                 rng.randint(-40, 40) if rng.random() < 0.6 else rng.randint(-span, span), rng.randint(0, 9))
                for _ in range(rng.randint(0, 40))]
        if rng.random() < 0.2:
            rows.append((-2 ** 31, 5))
            rows.append((2 ** 31 - 1, 5))
        for r in rows:
            db.execute("INSERT INTO v VALUES (?, ?)", r)
            oracle.execute("INSERT INTO v VALUES (?, ?)", r)
        for sql, params in [
                ("SELECT id FROM t WHERE a IN (SELECT k FROM v WHERE w > ?) ORDER BY id", [rng.randint(-1, 9)]),
                ("SELECT COUNT(*) FROM t WHERE b IN (SELECT k FROM v)", []),
                ("SELECT id FROM t WHERE a NOT IN (SELECT k FROM v WHERE w < ?) ORDER BY id", [rng.randint(0, 10)]),
                ("SELECT id FROM t WHERE (a IN (SELECT k FROM v)) IS NULL ORDER BY id", []),
                ("SELECT id, a IN (SELECT k FROM v) FROM t ORDER BY id", []),
                ("SELECT COUNT(*) FROM t WHERE c IN (SELECT k * 1 FROM v WHERE k IS NOT NULL)", []),
                ("SELECT COUNT(*) FROM t WHERE a IN (SELECT k FROM v) AND b > 0", []),
                ("SELECT COUNT(*) FROM t WHERE a IN (SELECT k FROM v) OR b IN (SELECT w FROM v)", []),
                ("SELECT COUNT(*) FROM t WHERE s IN (SELECT s FROM t AS u WHERE u.id < ?)", [rng.randint(0, 99)])]:
            want = oracle.execute(sql, params).fetchall()
            got = db.execute(sql, params)
            assert got == want, (sql, params, rows, got[:5], want[:5])
            checked += 1
        # The same statement with other parameters rebuilds the bits.
        sql = "SELECT COUNT(*) FROM t WHERE a IN (SELECT k FROM v WHERE w >= ?)"
        for w in (3, 7, 0, 10, 9):
            assert db.execute(sql, (w,)) == oracle.execute(sql, (w,)).fetchall(), (w, rows)
            checked += 1
    # Several plain aggregates of INTEGER columns under one filter fold in
    # one loop; BETWEEN and = on text test inline, NULL bounds included.
    wheres = [("", []), (" WHERE a < ?", [rng.randint(-40, 40)]), (" WHERE b BETWEEN ? AND ?", None),
              (" WHERE c >= ?", [None]), (" WHERE s = ?", ["s%04d" % rng.randrange(1000)]),
              (" WHERE s <> ?", ["s0370"]), (" WHERE a BETWEEN 5 AND -5", []), (" WHERE id BETWEEN ? AND ?", None),
              (" WHERE s LIKE 's01%'", []), (" WHERE a IN (SELECT k FROM v)", [])]
    for _ in range(300):
        aggs = [rng.choice(["COUNT(*)", "COUNT(a)", "SUM(b)", "MIN(c)", "MAX(a)", "SUM(id)", "MIN(id)", "COUNT(s)",
                            "MAX(s)", "COUNT(DISTINCT a)", "SUM(a) FILTER (WHERE b > 0)", "AVG(c)"])
                for _ in range(rng.randint(1, 5))]
        where, params = rng.choice(wheres)
        if params is None:
            params = [rng.choice([None, rng.randint(-40, 40)]), rng.choice([None, rng.randint(-40, 40)])]
            if "id" in where:
                params = [rng.randint(0, 900), rng.randint(0, 1100)]
        sql = f"SELECT {', '.join(aggs)} FROM t{where}"
        lite = sql.replace("SUM(a) FILTER (WHERE b > 0)", "SUM(CASE WHEN b > 0 THEN a END)")
        got = db.execute(sql, params)
        want = oracle.execute(lite, params).fetchall()
        got = [tuple(round(float(x), 6) if isinstance(x, (float,)) or type(x).__name__ == "Decimal" else x
                     for x in r) for r in got]
        want = [tuple(round(x, 6) if isinstance(x, float) else x for x in r) for r in want]
        assert got == want, (sql, params, got, want)
        checked += 1
    # A filtered left table joined on: rows its filter rejects skip ahead.
    for _ in range(100):
        lo, hi = rng.randint(-40, 40), rng.randint(-40, 40)
        for sql, params in [
                ("SELECT x.id, y.id FROM t AS x JOIN t AS y ON y.id = x.b + 50 WHERE x.a BETWEEN ? AND ? "
                 "ORDER BY 1, 2", [lo, hi]),
                ("SELECT x.c, COUNT(*), SUM(y.a) FROM t AS x JOIN t AS y ON y.id = x.id + 1 WHERE x.b < ? "
                 "GROUP BY x.c ORDER BY 1", [lo]),
                ("SELECT COUNT(*) FROM t AS x LEFT JOIN t AS y ON y.a = x.a AND y.id < 30 WHERE x.c = ?", [lo]),
                ("SELECT x.id FROM t AS x JOIN v ON v.k = x.a WHERE x.s = ? ORDER BY 1", ["s%04d" % (lo * 37 % 1000)])]:
            got = db.execute(sql, params)
            want = oracle.execute(sql, params).fetchall()
            assert got == want, (sql, params, got[:4], want[:4])
            checked += 1
    # Windows: INTEGER arithmetic over window and group cells compiles to
    # register programs; rows already in window order skip the sort.
    for sql in ["SELECT id, a - LAG(a) OVER (ORDER BY id) FROM t ORDER BY id",
                "SELECT id, a - LEAD(a, 2) OVER (PARTITION BY c ORDER BY id DESC) FROM t ORDER BY id",
                "SELECT id, RANK() OVER (PARTITION BY s ORDER BY a NULLS FIRST) FROM t ORDER BY id",
                "SELECT COUNT(*) FROM (SELECT ROW_NUMBER() OVER (PARTITION BY b ORDER BY id) AS rn FROM t) AS q "
                "WHERE rn <= 3",
                "SELECT COUNT(*) FROM (SELECT RANK() OVER (PARTITION BY c ORDER BY a NULLS FIRST) AS r FROM t) AS q "
                "WHERE r = 1",
                "SELECT id, SUM(a) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) FROM t ORDER BY id",
                "SELECT id, COUNT(*) OVER (PARTITION BY b) - 1 FROM t ORDER BY id",
                "SELECT id, ROW_NUMBER() OVER (ORDER BY id DESC) * 2 FROM t ORDER BY id",
                "SELECT b, SUM(a) * 2, MAX(a) - MIN(a), COUNT(*) + 1 FROM t GROUP BY b HAVING SUM(a) > 0 ORDER BY b",
                "SELECT b, c, MIN(a) + b FROM t WHERE b IS NOT NULL GROUP BY b, c HAVING COUNT(*) > 1 ORDER BY b, c"]:
        want = oracle.execute(sql).fetchall()
        got = db.execute(sql)
        assert got == want, (sql, got[:5], want[:5])
        checked += 1
    # Correlated EXISTS through an equality: once the query's automatic
    # index is built and exact, a key's presence answers it.
    for target in (db.execute, oracle.execute):
        target("CREATE TABLE o (id INTEGER PRIMARY KEY, item INTEGER, qty INTEGER, note TEXT)")
    for round_ in range(40):
        db.execute("DELETE FROM o")
        oracle.execute("DELETE FROM o")
        rows = [(i, None if rng.random() < 0.1 else rng.randint(-45, 45), rng.choice([None, rng.randint(0, 9)]),
                 rng.choice([None, "x", "y"])) for i in range(rng.randint(0, 120))]
        for r in rows:
            db.execute("INSERT INTO o VALUES (?, ?, ?, ?)", r)
            oracle.execute("INSERT INTO o VALUES (?, ?, ?, ?)", r)
        q = rng.randint(-1, 10)
        for sql, params in [
                ("SELECT COUNT(*) FROM t WHERE b > ? AND NOT EXISTS (SELECT 1 FROM o WHERE o.item = t.a)", [q]),
                ("SELECT id FROM t WHERE EXISTS (SELECT 1 FROM o WHERE o.item = t.a) ORDER BY id", []),
                ("SELECT id FROM t WHERE c = ? OR EXISTS (SELECT * FROM o WHERE t.b = o.item AND o.qty < ?) "
                 "ORDER BY id", [q, q]),
                ("SELECT COUNT(*) FROM t WHERE NOT EXISTS (SELECT 1 FROM o WHERE o.item = t.c AND o.qty IS NOT NULL "
                 "AND o.note = 'x')", []),
                ("SELECT COUNT(*) FROM t WHERE EXISTS (SELECT 1 FROM o WHERE o.item = t.a AND o.qty BETWEEN ? AND 7)",
                 [q]),
                ("SELECT COUNT(*) FROM t WHERE EXISTS (SELECT 1 FROM o WHERE o.item = t.a LIMIT 1)", []),
                ("SELECT COUNT(*) FROM t WHERE EXISTS (SELECT 1 FROM o WHERE o.item = t.a LIMIT 0)", []),
                ("SELECT COUNT(*) FROM t WHERE EXISTS (SELECT 1 FROM o WHERE o.item = t.a LIMIT 1 OFFSET 1)", []),
                ("SELECT COUNT(*) FROM t WHERE EXISTS (SELECT COUNT(*) FROM o WHERE o.item = t.a)", []),
                ("SELECT COUNT(*) FROM t WHERE EXISTS (SELECT 1 FROM o WHERE o.item = t.a + 1)", []),
                ("SELECT COUNT(*) FROM t WHERE a IS NOT NULL AND NOT EXISTS (SELECT 1 FROM o WHERE o.item = t.id - 1)",
                 []),
                ("SELECT COUNT(*) FROM t WHERE EXISTS (SELECT 1 FROM o WHERE o.note = t.s)", []),
                # Set operation inputs read the queries around the compound.
                ("SELECT COUNT(*) FROM t WHERE EXISTS (SELECT 1 FROM o WHERE o.item = t.a "
                 "UNION SELECT 1 FROM o WHERE o.qty = t.b)", []),
                ("SELECT id, (SELECT COUNT(*) FROM (SELECT item FROM o WHERE o.item < t.a "
                 "UNION SELECT qty FROM o WHERE o.qty > t.b) AS u) FROM t ORDER BY id", []),
                ("SELECT COUNT(*) FROM t WHERE t.a IN (SELECT item FROM o WHERE o.qty > t.b EXCEPT SELECT qty FROM o)",
                 []),
                ("SELECT COUNT(*) FROM t WHERE EXISTS (SELECT item FROM o WHERE o.qty = t.c INTERSECT SELECT t.a)", []),
                ("SELECT id, (SELECT SUM(x) FROM (SELECT qty AS x FROM o WHERE o.item = t.a UNION ALL "
                 "SELECT t.b WHERE t.b > ? UNION ALL SELECT qty FROM o WHERE o.item = t.c) AS u) FROM t ORDER BY id",
                 [q])]:
            want = oracle.execute(sql, params).fetchall()
            got = db.execute(sql, params)
            assert got == want, (sql, params, rows[:8], got[:5], want[:5])
            checked += 1
        # The same statement after the table changes, and with new parameters.
        sql = "SELECT COUNT(*) FROM t WHERE a > ? AND EXISTS (SELECT 1 FROM o WHERE o.item = t.b AND o.qty > ?)"
        for p in ([0, 3], [-10, 0], [5, 8]):
            assert db.execute(sql, p) == oracle.execute(sql, p).fetchall(), (sql, p)
            k = rng.randint(-45, 45)
            db.execute("UPDATE o SET item = ? WHERE id % 3 = 0", (k,))
            oracle.execute("UPDATE o SET item = ? WHERE id % 3 = 0", (k,))
            checked += 1
    # Changes reading the table they change see it as it was.
    for target in (db.execute, oracle.execute):
        target("CREATE TABLE w (id INTEGER PRIMARY KEY, k INTEGER)")
        target("INSERT INTO w SELECT id, a FROM t WHERE id <= 200")
        target("DELETE FROM w WHERE NOT EXISTS (SELECT 1 FROM w AS u WHERE u.k = w.id - 1)")
        target("UPDATE w SET k = k + 100 WHERE EXISTS (SELECT 1 FROM w AS u WHERE u.k = w.id)")
    assert db.execute("SELECT id, k FROM w ORDER BY id") == oracle.execute("SELECT id, k FROM w ORDER BY id").fetchall()
    checked += 1
    db.execute("CREATE TABLE ov (id INTEGER PRIMARY KEY, x INTEGER)")
    db.execute("INSERT INTO ov VALUES (1, 5), (2, 2147483647), (3, -1)")
    assert db.execute("SELECT MIN(x), MAX(x), COUNT(*) FROM ov") == [(-1, 2147483647, 3)]
    # A sum of INTEGERs is a BIGINT: past 2^31 it goes on.
    for sql, want in (("SELECT SUM(x), COUNT(*) FROM ov", [(2147483651, 3)]),
                      ("SELECT MIN(x), SUM(x) FROM ov WHERE id > 0", [(-1, 2147483651)])):
        assert db.execute(sql) == want, (sql, db.execute(sql))
        checked += 1
    db.close()
    return checked


def inserts(dsadb, rng):
    """Random write scripts against SQLite: plain single-row INSERTs in and
    out of transactions, with savepoints, rollbacks and failing rows."""
    checked = 0
    for round_ in range(30):
        db = dsadb.connect()
        oracle = sqlite3.connect(":memory:", isolation_level=None)
        for stmt in ("CREATE TABLE w (id INTEGER PRIMARY KEY, a INTEGER NOT NULL, b VARCHAR(8) NOT NULL)",
                     "CREATE TABLE v (x INTEGER, y VARCHAR(8))"):
            db.execute(stmt)
            oracle.execute(stmt)
        in_tx = False
        savepoints = []
        for step in range(150):
            r = rng.random()
            try_ours = try_theirs = None
            if r < 0.55:
                key = rng.randint(1, 60)
                a = None if rng.random() < 0.05 else rng.randint(-5, 5)
                b = rng.choice(["p", "q", "rr", "s" * 5])
                sql, params = "INSERT INTO w VALUES (?, ?, ?)", (key, a, b)
                if rng.random() < 0.3:
                    sql, params = "INSERT INTO w (b, id, a) VALUES (?, ?, ?)", (b, key, a)
                if rng.random() < 0.2:
                    sql, params = "INSERT INTO v VALUES (?, ?)", (rng.randint(0, 9), b)
            elif r < 0.65:
                lo = rng.randint(0, 60)
                sql, params = rng.choice([
                    ("UPDATE w SET a = a + 1 WHERE id % 3 = ?", (rng.randint(0, 2),)),
                    ("UPDATE w SET a = a + 1 WHERE id BETWEEN ? AND ?", (lo, lo + rng.randint(0, 9))),
                    ("UPDATE w SET b = 'u', a = a - id WHERE id >= ? AND id < ?", (lo, lo + 5)),
                    # A NULL for the NOT NULL column part way through: nothing changes.
                    ("UPDATE w SET a = CASE WHEN id = ? THEN NULL ELSE a + 1 END WHERE id BETWEEN ? AND ?",
                     (lo + 2, lo, lo + 6)),
                    ("UPDATE w SET a = a * 2, b = 'v' WHERE id = ?", (lo,)),
                ])
            elif r < 0.72:
                sql, params = "DELETE FROM w WHERE id > ?", (rng.randint(30, 60),)
            elif r < 0.80 and not in_tx:
                sql, params = "BEGIN", ()
            elif r < 0.86 and in_tx:
                name = "s%d" % len(savepoints)
                sql, params = "SAVEPOINT " + name, ()
            elif r < 0.91 and savepoints:
                sql, params = "ROLLBACK TO SAVEPOINT " + rng.choice(savepoints), ()
            elif r < 0.96 and in_tx:
                sql, params = rng.choice(["COMMIT", "ROLLBACK"]), ()
            else:
                continue
            try:
                db.execute(sql, params)
            except dsadb.Error as e:
                try_ours = e.code
            try:
                oracle.execute(sql, params)
            except sqlite3.Error as e:
                try_theirs = str(e)
            assert (try_ours is None) == (try_theirs is None), (sql, params, try_ours, try_theirs)
            if try_ours is None:
                if sql == "BEGIN":
                    in_tx, savepoints = True, []
                elif sql.startswith("SAVEPOINT"):
                    savepoints.append(sql.split()[1])
                elif sql.startswith("ROLLBACK TO"):
                    savepoints = savepoints[:savepoints.index(sql.split()[-1]) + 1]
                elif sql in ("COMMIT", "ROLLBACK"):
                    in_tx, savepoints = False, []
            for table in ("w", "v"):
                got = db.execute(f"SELECT * FROM {table} ORDER BY 1, 2")
                want = oracle.execute(f"SELECT * FROM {table} ORDER BY 1, 2").fetchall()
                assert got == want, (round_, step, sql, params, table, got[:5], want[:5])
            checked += 1
        if in_tx:
            db.execute("ROLLBACK")
            oracle.execute("ROLLBACK")
        db.close()
    # A prepared INSERT sees constraints, indexes and triggers added later.
    db = dsadb.connect()
    db.execute("CREATE TABLE c (id INTEGER PRIMARY KEY, a INTEGER, b TEXT)")
    db.execute("INSERT INTO c VALUES (?, ?, ?)", (1, 5, "x"))
    db.execute("ALTER TABLE c ADD CONSTRAINT positive CHECK (a > 0)")
    try:
        db.execute("INSERT INTO c VALUES (?, ?, ?)", (2, -1, "y"))
        raise AssertionError("CHECK added after prepare was skipped")
    except dsadb.Error:
        pass
    db.execute("CREATE UNIQUE INDEX c_b ON c (b)")
    try:
        db.execute("INSERT INTO c VALUES (?, ?, ?)", (3, 1, "x"))
        raise AssertionError("UNIQUE index added after prepare was skipped")
    except dsadb.Error:
        pass
    db.execute("CREATE TABLE log (n INTEGER)")
    db.execute("CREATE TRIGGER c_log AFTER INSERT ON c FOR EACH ROW INSERT INTO log VALUES (NEW.id)")
    db.execute("INSERT INTO c VALUES (?, ?, ?)", (4, 1, "z"))
    assert db.execute("SELECT n FROM log") == [(4,)]
    assert db.execute("SELECT id FROM c ORDER BY id") == [(1,), (4,)]
    # Statement-level rollback inside a transaction keeps earlier rows.
    db.execute("BEGIN")
    db.execute("INSERT INTO log VALUES (?)", (10,))
    db.execute("INSERT INTO log VALUES (?)", (11,))
    try:
        db.execute("INSERT INTO log VALUES (?)", ("not a number",))
    except dsadb.Error:
        pass
    db.execute("INSERT INTO log VALUES (?)", (12,))
    db.execute("ROLLBACK")
    assert db.execute("SELECT n FROM log ORDER BY n") == [(4,)]
    db.execute("BEGIN READ ONLY")
    try:
        db.execute("INSERT INTO log VALUES (?)", (13,))
        raise AssertionError("insert in a READ ONLY transaction")
    except dsadb.Error:
        pass
    db.execute("ROLLBACK")
    # executemany keeps its statement while the rows' iterator runs others,
    # enough to overflow the statement cache, and prepares it again when
    # a schema change between rows makes it stale.
    db.execute("CREATE TABLE em (id INTEGER PRIMARY KEY, v INTEGER)")

    def rows():
        for i in range(300):
            db.execute(f"SELECT {i} + COUNT(*) FROM em WHERE id < ?", (i,))
            yield (i, i * 2)
    db.executemany("INSERT INTO em VALUES (?, ?)", rows())
    assert db.execute("SELECT COUNT(*), SUM(v) FROM em") == [(300, 2 * sum(range(300)))]

    def recreated():
        yield (1000, 1)
        db.execute("DROP TABLE em")
        db.execute("CREATE TABLE em (id INTEGER PRIMARY KEY, v INTEGER)")
        yield (1001, 2)
        yield (1002, 3)
    db.executemany("INSERT INTO em VALUES (?, ?)", recreated())
    assert db.execute("SELECT id, v FROM em ORDER BY id") == [(1001, 2), (1002, 3)]
    db.close()
    return checked + 10


def cli(binary, *args):
    subprocess.run([binary, *args], check=True, stdout=subprocess.DEVNULL)


def paged(dsadb, binary, rng, folder):
    checked = 0
    snap = os.path.join(folder, "p.snap")
    # 2600 ordered keys; 1700 keys ascending by block but shuffled inside each
    # block; and text rows wide enough that tight limits refuse to cache.
    script = ["CREATE TABLE o (id INTEGER PRIMARY KEY, v INTEGER, w INTEGER)",
              "INSERT INTO o SELECT value, value % 97, value % 13 FROM generate_series(1, 2600)",
              "CREATE TABLE u (id INTEGER PRIMARY KEY, v INTEGER)",
              "CREATE TABLE x (id INTEGER PRIMARY KEY, label TEXT, n INTEGER)",
              "INSERT INTO x SELECT value, REPEAT('label ', 1 + value % 40) || CAST(value AS VARCHAR(12)), value % 5 FROM generate_series(1, 1200)",
              "CREATE TABLE nk (k INTEGER, t TEXT)",
              "INSERT INTO nk SELECT value % 211, REPEAT('z', value % 7) FROM generate_series(1, 1500)"]
    keys = []
    for block in range(7):
        chunk = list(range(block * 256 + 1, min(block * 256 + 257, 1701)))
        rng.shuffle(chunk)
        keys.extend(chunk)
    for start in range(0, len(keys), 100):
        script.append("INSERT INTO u VALUES " + ",".join(f"({k}, {k * 7 % 101})" for k in keys[start:start + 100]))
    cli(binary, "--save", snap, "-e", ";".join(script))
    live = os.path.join(folder, "live")
    cli(binary, "--database", live, "-e", ";".join(script + [
        "CHECKPOINT",
        "UPDATE o SET v = v + 1000 WHERE id % 50 = 0",
        "DELETE FROM o WHERE id % 77 = 0",
        "UPDATE x SET label = 'changed' WHERE id % 9 = 0",
        "INSERT INTO o SELECT value, 5, 6 FROM generate_series(3001, 3300)"]))

    def queries():
        for _ in range(350):
            k = rng.randint(-10, 3400)
            yield "SELECT v, w FROM o WHERE id = ?", (k,)
            yield "SELECT SUM(v), COUNT(*) FROM o WHERE id BETWEEN ? AND ?", (k, k + rng.randint(0, 300))
            yield "SELECT id FROM o WHERE id > ? AND id <= ? AND w = 3 ORDER BY id", (k, k + 40)
            yield "SELECT v FROM u WHERE id = ?", (rng.randint(1, 1705),)
            j = rng.randint(1, 1700)
            yield "SELECT id, v FROM u WHERE id BETWEEN ? AND ? ORDER BY id", (j, j + 30)
            yield "SELECT label, n FROM x WHERE id = ?", (rng.randint(1, 1201),)
            yield "SELECT COUNT(*) FROM x WHERE id >= ? AND n = 2", (rng.randint(1, 1200),)
            j = rng.randint(1, 1700)
            yield "SELECT id, v FROM u WHERE id BETWEEN ? AND ? ORDER BY ROW_ID() DESC", (j, j + 25)
            yield "SELECT id FROM o WHERE id > ? AND id < ? ORDER BY ROW_ID() DESC LIMIT 7", (k, k + 90)
            yield "SELECT id, v FROM o WHERE id IN (?, ?, ?) ORDER BY id", (k, k + 300, rng.randint(1, 3300))
            yield "SELECT SUM(v) FROM u WHERE id IN (?, ?) AND v > ?", (j, j + 2, rng.randint(0, 50))
            yield "SELECT COUNT(*), SUM(k), MAX(t) FROM nk WHERE k > ?", (rng.randint(0, 210),)
        for _ in range(6):
            yield "SELECT SUM(v), MIN(w), MAX(id), COUNT(*) FROM o", ()
            yield "SELECT v, COUNT(*) FROM o GROUP BY v ORDER BY v", ()
            yield "SELECT id FROM u ORDER BY v DESC, id LIMIT 12", ()
            yield "SELECT COUNT(*), MAX(label) FROM x", ()
            yield "SELECT k, COUNT(*), MIN(t) FROM nk GROUP BY k ORDER BY k LIMIT 9", ()
            yield "SELECT id FROM o ORDER BY ROW_ID() DESC LIMIT 4", ()
            yield "SELECT a.id, b.v FROM u a JOIN o b ON a.id = b.id WHERE a.v < 5 ORDER BY a.id", ()

    for source in ({"snapshot": snap}, {"live": live, "reader": True}):
        resident = dsadb.connect(load=snap) if "snapshot" in source else dsadb.connect(live=live)
        expected = [(sql, args, resident.execute(sql, args)) for sql, args in queries()]
        resident.close()
        for limit in (None, 1000000, 500000):
            options = dict(source)
            if limit:
                options["memory_limit"] = limit
            reader = dsadb.connect(**options)
            for sql, args, want in expected:
                got = reader.execute(sql, args)
                assert got == want, (source, limit, sql, args, got[:3], want[:3])
                checked += 1
            # Reads stay read-only.
            try:
                reader.execute("DELETE FROM o")
                raise AssertionError("paged write passed")
            except dsadb.Error as e:
                assert e.code == -10, e
            reader.close()
    return checked


def main():
    lib, module_path, binary = sys.argv[1:4]
    del lib
    dsadb = load_module(module_path)
    rng = random.Random(2086)
    counts = {"filters": filters(dsadb, rng), "mutations": mutations(dsadb, rng),
              "sorts": sorting(dsadb, rng), "latency paths": latency_paths(dsadb, rng),
              "insert scripts": inserts(dsadb, rng)}
    with tempfile.TemporaryDirectory() as folder:
        counts["paged reads"] = paged(dsadb, binary, rng, folder)
    print("fast paths: " + ", ".join(f"{v} {k}" for k, v in counts.items()))


if __name__ == "__main__":
    main()
