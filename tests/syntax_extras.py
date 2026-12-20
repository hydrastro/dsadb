#!/usr/bin/env python3
"""SQL syntax added in 0.87.0, against sqlite3 or a Python model.

* Nested bracketed comments, the UNKNOWN literal, U& identifiers.
* Row value predicates: (a, b) IS [NOT] NULL, comparisons with a row
  subquery, = ANY and <> ALL with a row subquery.
* Multiple column assignment: UPDATE, MERGE and ON CONFLICT SET (a, b) = row
  value constructor or row subquery, with parameters bound once.
* SINH, COSH, TANH; CURRENT_TIMESTAMP (p) and kin.
* NTH_VALUE ... FROM LAST, against FROM FIRST over the mirrored window.
* Hypothetical set functions RANK, DENSE_RANK, PERCENT_RANK and CUME_DIST
  WITHIN GROUP, against a Python model, also with spilled sorts.
* CREATE RECURSIVE VIEW, JOIN ... USING (...) AS name, delta tables without
  a correlation name.
* Extended simple CASE (WHEN < 5, WHEN 1, 2, WHEN IS NULL, ...) against the
  equivalent searched CASE in SQLite.
* SUBSTRING (s SIMILAR p ESCAPE e) against a brute-force regular expression
  model; USING CHARACTERS and USING OCTETS.

Usage: syntax_extras.py DSADB_MODULE.so DSADB_CLI
"""
import importlib.util
import math
import random
import re
import sqlite3
import subprocess
import sys


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def raises(dsadb, db, sql, params=(), code=None, text=None):
    try:
        db.execute(sql, params)
    except dsadb.Error as e:
        assert code is None or e.code == code, (sql, e, e.code, code)
        assert text is None or text in str(e), (sql, str(e), text)
        return
    raise AssertionError("expected an error: " + sql)


def same(a, b):
    return sorted(map(repr, a)) == sorted(map(repr, b))


def lexical(dsadb, cli):
    db = dsadb.connect()
    checks = 0
    # Comments nest; a ; inside one does not end a statement.
    assert db.execute("SELECT /* a /* nested ; */ still comment */ 1 /**/ + /* x */ 2") == [(3,)]
    assert db.execute("SELECT 1 /* /* /* deep */ */ */") == [(1,)]
    raises(dsadb, db, "SELECT 1 /* /* */", code=-4, text="unterminated")
    out = subprocess.run([cli, "-e", "SELECT 1 /* ; /* ; */ ; */ AS a; SELECT 2 AS b"],
                         capture_output=True, text=True)
    assert out.returncode == 0 and out.stdout.split() == ["a", "1", "b", "2"], out
    checks += 4
    # UNKNOWN is the null BOOLEAN.
    rows = db.execute("SELECT UNKNOWN IS UNKNOWN, UNKNOWN IS NULL, NOT UNKNOWN, TRUE AND UNKNOWN, "
                      "FALSE AND UNKNOWN, TRUE OR UNKNOWN, FALSE OR UNKNOWN, UNKNOWN = TRUE")
    assert rows == [(True, True, None, None, False, True, None, None)], rows
    db.execute("CREATE TABLE flags (id INTEGER PRIMARY KEY, f BOOLEAN DEFAULT UNKNOWN, \"unknown\" INTEGER)")
    db.execute("INSERT INTO flags (id, \"unknown\") VALUES (1, 5)")
    assert db.execute("SELECT f, \"unknown\", f IS UNKNOWN FROM flags") == [(None, 5, True)]
    raises(dsadb, db, "CREATE TABLE bad (n INTEGER DEFAULT UNKNOWN)", code=-5)
    raises(dsadb, db, "SELECT UNKNOWN + 1", code=-5)
    checks += 4
    # U& identifiers, with the default and a chosen escape character.
    db.execute('CREATE TABLE U&"t\\00e4ble" (U&"c\\0061l" INTEGER)')
    db.execute('INSERT INTO "täble" VALUES (7)')
    assert db.execute('SELECT "cal" FROM U&"t\\00E4ble"') == [(7,)]
    assert db.execute('SELECT U&"c#0061l" UESCAPE \'#\' FROM "täble"') == [(7,)]
    assert db.execute('SELECT U&"\\+000063al" FROM "täble"') == [(7,)]
    raises(dsadb, db, 'SELECT U&"c\\00zz" FROM "täble"', code=-4)
    raises(dsadb, db, 'SELECT U&"cal" UESCAPE \'+\' FROM "täble"', code=-4)
    checks += 5
    return checks


def row_model(left, right, op):
    """SQL row comparison: True, False or None (8.2)."""
    if op in ("IS DISTINCT FROM", "IS NOT DISTINCT FROM"):
        equal = all((x is None and y is None) or (x is not None and y is not None and x == y)
                    for x, y in zip(left, right))
        return (not equal) if op == "IS DISTINCT FROM" else equal
    if op in ("=", "<>"):
        if any(x is not None and y is not None and x != y for x, y in zip(left, right)):
            return op == "<>"
        if any(x is None or y is None for x, y in zip(left, right)):
            return None
        return op == "="
    for x, y in zip(left, right):
        if x is None or y is None:
            return None
        if x != y:
            return {"<": x < y, "<=": x < y, ">": x > y, ">=": x > y}[op]
    return op in ("<=", ">=")


def rows(dsadb, rng):
    db = dsadb.connect()
    oracle = sqlite3.connect(":memory:")
    checks = 0
    for trial in range(40):
        for c in (db, oracle):
            c.execute("DROP TABLE IF EXISTS t")
            c.execute("DROP TABLE IF EXISTS u")
            c.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c INTEGER)")
            c.execute("CREATE TABLE u (id INTEGER PRIMARY KEY, x INTEGER, y INTEGER, z INTEGER)")
        pick = lambda: None if rng.random() < 0.2 else rng.randint(0, 3)
        t = [(i, pick(), pick(), pick()) for i in range(rng.randint(1, 12))]
        u = [(i, pick(), pick(), pick()) for i in range(rng.randint(0, 6))]
        for c in (db, oracle):
            for r in t:
                c.execute("INSERT INTO t VALUES (?, ?, ?, ?)", r)
            for r in u:
                c.execute("INSERT INTO u VALUES (?, ?, ?, ?)", r)
        # (a, b) IS [NOT] NULL: every field NULL, or none.
        got = db.execute("SELECT id, (a, b) IS NULL, (a, b, c) IS NOT NULL, NOT (a, b) IS NULL FROM t")
        want = [(r[0], r[1] is None and r[2] is None, None not in r[1:], not (r[1] is None and r[2] is None))
                for r in t]
        assert same(got, want), (got, want)
        checks += 1
        for op in ("=", "<>", "<", "<=", ">", ">=", "IS DISTINCT FROM", "IS NOT DISTINCT FROM"):
            k = rng.randint(-1, len(u))
            sql = "SELECT id, (a, b) %s (SELECT x, y FROM u WHERE id = %d) FROM t" % (op, k)
            got = db.execute(sql)
            row = [r for r in u if r[0] == k]
            other = (row[0][1], row[0][2]) if row else (None, None)
            want = [(r[0], row_model((r[1], r[2]), other, op)) for r in t]
            assert same(got, want), (sql, got, want, u)
            if op in ("=", "<>", "<", "<=", ">", ">="):
                lite = oracle.execute(sql).fetchall()
                assert same(got, [(i, None if v is None else bool(v)) for i, v in lite]), (sql, got, lite)
            # Correlated, three fields.
            sql = "SELECT id FROM t WHERE (a, b, c) %s (SELECT x, y, z FROM u WHERE u.id = t.id)" % op
            got = db.execute(sql)
            want = []
            for r in t:
                match = [s for s in u if s[0] == r[0]]
                other = match[0][1:] if match else (None, None, None)
                if row_model(r[1:], other, op):
                    want.append((r[0],))
            assert same(got, want), (sql, got, want)
            checks += 2
        for sql, lite in (("SELECT id FROM t WHERE (a, b) = ANY (SELECT x, y FROM u)",
                           "SELECT id FROM t WHERE (a, b) IN (SELECT x, y FROM u)"),
                          ("SELECT id FROM t WHERE (a, b) <> ALL (SELECT x, y FROM u)",
                           "SELECT id FROM t WHERE (a, b) NOT IN (SELECT x, y FROM u)"),
                          ("SELECT id FROM t WHERE (a, b) = SOME (SELECT x, y FROM u WHERE z IS NOT NULL)",
                           "SELECT id FROM t WHERE (a, b) IN (SELECT x, y FROM u WHERE z IS NOT NULL)")):
            assert same(db.execute(sql), oracle.execute(lite).fetchall()), sql
            checks += 1
    raises(dsadb, db, "SELECT (1, 2) = (SELECT 1)", code=-5)
    raises(dsadb, db, "SELECT (1, 2) < ANY (SELECT 1, 2)", code=-4)
    db.execute("INSERT INTO u VALUES (100, 1, 1, 1), (101, 1, 1, 1)")
    raises(dsadb, db, "SELECT (1, 1) = (SELECT x, y FROM u WHERE id >= 100)", code=-8)
    return checks + 3


def assignments(dsadb, rng):
    db = dsadb.connect()
    oracle = sqlite3.connect(":memory:")
    checks = 0
    for c in (db, oracle):
        c.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c TEXT)")
        c.execute("CREATE TABLE u (id INTEGER PRIMARY KEY, x INTEGER, y INTEGER, s TEXT)")
    for i in range(30):
        for c in (db, oracle):
            c.execute("INSERT INTO t VALUES (?, ?, ?, ?)", (i, i % 7, i % 5, "t%d" % i))
            c.execute("INSERT INTO u VALUES (?, ?, ?, ?)", (i, 100 + i, 200 + i, "u%d" % i))
    statements = [
        ("UPDATE t SET (a, b) = (b, a) WHERE id % 3 = 0", ()),
        ("UPDATE t SET (a, c) = (a + 1, 'x' || c), b = b * 2 WHERE id < ?", (10,)),
        ("UPDATE t SET (a, b, c) = (SELECT x, y, s FROM u WHERE u.id = t.id) WHERE id > ?", (24,)),
        ("UPDATE t SET (b, a) = (SELECT y, x FROM u WHERE u.id = ?) WHERE id = ?", (3, 5)),
        ("UPDATE t SET (a) = (SELECT x FROM u WHERE u.id = t.id + ?), c = ? WHERE id BETWEEN ? AND ?",
         (1, "p", 11, 14)),
        ("UPDATE t SET (a, b) = (SELECT x, y FROM u WHERE u.id = -1) WHERE id = 7", ()),
        ("UPDATE t SET (a, b) = ROW (b + ?, a - ?) WHERE id IN (?, ?)", (1, 2, 8, 9)),
    ]
    for sql, params in statements:
        db.execute(sql, params)
        oracle.execute(sql.replace("ROW (", "("), params)
        assert db.execute("SELECT * FROM t ORDER BY id") == oracle.execute("SELECT * FROM t ORDER BY id").fetchall(), sql
        checks += 1
    # Prepared once, run with new parameters: every field's copy binds them.
    for k in range(5):
        params = (rng.randint(0, 29), rng.randint(0, 29))
        sql = "UPDATE t SET (c, a, b) = (SELECT s, y, x FROM u WHERE u.id = ?) WHERE id = ?"
        db.execute(sql, params)
        oracle.execute(sql, params)
        assert db.execute("SELECT * FROM t ORDER BY id") == oracle.execute("SELECT * FROM t ORDER BY id").fetchall()
        checks += 1
    # ON CONFLICT and MERGE take the same forms.
    sql = "INSERT INTO t VALUES (?, 0, 0, 'n') ON CONFLICT (id) DO UPDATE SET (a, c) = (excluded.a + t.b, 'up')"
    for k in (2, 40):
        db.execute(sql, (k,))
        oracle.execute(sql, (k,))
    assert db.execute("SELECT * FROM t ORDER BY id") == oracle.execute("SELECT * FROM t ORDER BY id").fetchall()
    db.execute("MERGE INTO t USING u ON t.id = u.id WHEN MATCHED AND u.id < 4 THEN UPDATE SET (a, b) = (u.y, u.x), "
               "c = 'm' WHEN MATCHED AND u.id = 4 THEN UPDATE SET (a, b) = (SELECT 1, 2)")
    oracle.execute("UPDATE t SET (a, b) = (SELECT y, x FROM u WHERE u.id = t.id), c = 'm' WHERE id < 4")
    oracle.execute("UPDATE t SET (a, b) = (1, 2) WHERE id = 4")
    assert db.execute("SELECT * FROM t ORDER BY id") == oracle.execute("SELECT * FROM t ORDER BY id").fetchall()
    checks += 2
    raises(dsadb, db, "UPDATE t SET (a, b) = (1, 2, 3)", code=-4, text="differ in number")
    raises(dsadb, db, "UPDATE t SET (a, b, c) = (1, 2)", code=-4, text="differ in number")
    raises(dsadb, db, "UPDATE t SET (a, b) = (SELECT 1)", code=-5, text="differ in number")
    raises(dsadb, db, "UPDATE t SET (a, b) = (SELECT x, y FROM u)", code=-8)
    raises(dsadb, db, "UPDATE t SET (a, a) = (1, 2)", code=-8)
    raises(dsadb, db, "INSERT INTO t VALUES (1, 0, 0, 'n') ON CONFLICT (id) DO UPDATE SET (a, b) = (SELECT 1, 2)",
           code=-4)
    return checks + 6


def scalars(dsadb):
    db = dsadb.connect()
    checks = 0
    for x in (-3.5, -1, 0, 0.25, 1, 2, 20):
        got = db.execute("SELECT SINH(?), COSH(?), TANH(?)", (float(x), float(x), float(x)))[0]
        for g, w in zip(got, (math.sinh(x), math.cosh(x), math.tanh(x))):
            assert abs(g - w) <= 1e-12 * max(1.0, abs(w)), (x, got)
        checks += 1
    assert db.execute("SELECT SINH(NULL), TANH(1000)") == [(None, 1.0)]
    raises(dsadb, db, "SELECT COSH(1000)", code=-6)
    raises(dsadb, db, "SELECT SINH('a')", code=-5)
    # CURRENT_TIMESTAMP (p) rounds like a cast to TIMESTAMP (p).
    db.set_clock("2024-02-29 23:59:59.987654")
    got = db.execute("SELECT CURRENT_TIMESTAMP(0), CURRENT_TIMESTAMP(1), CURRENT_TIMESTAMP(3), "
                     "CURRENT_TIMESTAMP(6), LOCALTIMESTAMP(2), CURRENT_TIME(0), LOCALTIME(4), CURRENT_TIMESTAMP")
    assert got == [("2024-03-01 00:00:00+00:00", "2024-03-01 00:00:00+00:00", "2024-02-29 23:59:59.988+00:00",
                    "2024-02-29 23:59:59.987654+00:00", "2024-02-29 23:59:59.99", "00:00:00+00:00",
                    "23:59:59.9877", "2024-02-29 23:59:59.987654+00:00")], got
    for p in range(7):
        assert db.execute("SELECT CURRENT_TIMESTAMP(%d) = CAST(CURRENT_TIMESTAMP AS TIMESTAMP(%d))" % (p, p)) == \
            [(True,)]
    db.execute("CREATE TABLE stamped (id INTEGER, at TIMESTAMP(0) DEFAULT CURRENT_TIMESTAMP(0))")
    db.execute("INSERT INTO stamped (id) VALUES (1)")
    assert db.execute("SELECT at FROM stamped") == [("2024-03-01 00:00:00",)]
    raises(dsadb, db, "SELECT CURRENT_TIMESTAMP(7)", code=-4)
    raises(dsadb, db, "SELECT CURRENT_DATE(1)", code=-4)
    # Literal fractions past microseconds round (F555), carrying into the
    # seconds, the day, and around midnight for TIME.
    got = db.execute("SELECT TIMESTAMP '2020-01-01 00:00:00.1234567', TIMESTAMP '2020-01-01 00:00:00.1234564', "
                     "TIMESTAMP '2020-12-31 23:59:59.99999950', TIME '01:02:03.123456789', "
                     "TIME '23:59:59.9999996', CAST(TIME '01:02:03.5' AS TIME(0))")
    assert got == [("2020-01-01 00:00:00.123457", "2020-01-01 00:00:00.123456", "2021-01-01 00:00:00",
                    "01:02:03.123457", "00:00:00", "01:02:04")], got
    raises(dsadb, db, "SELECT TIME '01:02:03.1234567x'", code=-6)
    raises(dsadb, db, "SELECT TIMESTAMP '9999-12-31 23:59:59.9999999'", code=-6)
    return checks + 16


def nth_from_last(dsadb, rng):
    db = dsadb.connect()
    oracle = sqlite3.connect(":memory:")
    checks = 0
    for c in (db, oracle):
        c.execute("CREATE TABLE w (id INTEGER PRIMARY KEY, g INTEGER, v INTEGER)")
    for i in range(60):
        r = (i, rng.randint(0, 3), None if rng.random() < 0.3 else rng.randint(-9, 9))
        db.execute("INSERT INTO w VALUES (?, ?, ?)", r)
        oracle.execute("INSERT INTO w VALUES (?, ?, ?)", r)
    bounds = ["UNBOUNDED PRECEDING", "3 PRECEDING", "1 PRECEDING", "CURRENT ROW", "1 FOLLOWING", "2 FOLLOWING",
              "UNBOUNDED FOLLOWING"]
    mirror = {"UNBOUNDED PRECEDING": "UNBOUNDED FOLLOWING", "UNBOUNDED FOLLOWING": "UNBOUNDED PRECEDING",
              "CURRENT ROW": "CURRENT ROW"}
    for b in ("1", "2", "3"):
        mirror[b + " PRECEDING"] = b + " FOLLOWING"
        mirror[b + " FOLLOWING"] = b + " PRECEDING"
    for trial in range(300):
        i = rng.randrange(len(bounds))
        j = rng.randrange(i, len(bounds))
        if bounds[i] == "UNBOUNDED FOLLOWING" or bounds[j] == "UNBOUNDED PRECEDING":
            continue
        lo, hi = bounds[i], bounds[j]
        k = rng.randint(1, 4)
        part = "PARTITION BY g " if rng.random() < 0.5 else ""
        exclude = rng.choice(["", " EXCLUDE CURRENT ROW", " EXCLUDE NO OTHERS"])
        nulls = rng.choice(["", " IGNORE NULLS", " RESPECT NULLS"])
        last = ("SELECT id, NTH_VALUE(v, %d) FROM LAST%s OVER (%sORDER BY id ROWS BETWEEN %s AND %s%s) FROM w"
                % (k, nulls, part, lo, hi, exclude))
        first = ("SELECT id, NTH_VALUE(v, %d) FROM FIRST%s OVER (%sORDER BY id DESC ROWS BETWEEN %s AND %s%s) "
                 "FROM w" % (k, nulls, part, mirror[hi], mirror[lo], exclude))
        got = db.execute(last)
        assert same(got, db.execute(first)), (last, first)
        if not nulls.strip().startswith("IGNORE"):
            plain = first.replace(" FROM FIRST", "").replace(" RESPECT NULLS", "")
            assert same(got, oracle.execute(plain).fetchall()), (last, plain)
        checks += 1
    # FROM FIRST and FROM LAST of the same window are different calls.
    got = db.execute("SELECT NTH_VALUE(v, 2) OVER w, NTH_VALUE(v, 2) FROM LAST OVER w FROM w AS t "
                     "WINDOW w AS (ORDER BY id ROWS BETWEEN 2 PRECEDING AND 2 FOLLOWING)")
    want = oracle.execute("SELECT NTH_VALUE(v, 2) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND 2 FOLLOWING), "
                          "NTH_VALUE(v, 2) OVER (ORDER BY id DESC ROWS BETWEEN 2 PRECEDING AND 2 FOLLOWING) "
                          "FROM w ORDER BY id").fetchall()
    assert same(got, want), (got, want)
    return checks + 1


def hypothetical_model(group, hypo, keys, kind):
    """keys: [(descending, nulls_first)]; the engine sorts NULL first by default."""
    def compare(a, b):
        for x, y, (desc, nulls_first) in zip(a, b, keys):
            if x is None and y is None:
                continue
            if x is None or y is None:
                first = x is None
                return -1 if first == nulls_first else 1
            if x != y:
                less = x < y
                if desc:
                    less = not less
                return -1 if less else 1
        return 0
    before = [r for r in group if compare(r, hypo) < 0]
    peers = [r for r in group if compare(r, hypo) == 0]
    n = len(group)
    if kind == "RANK":
        return len(before) + 1
    if kind == "DENSE_RANK":
        return len({tuple(r) for r in before}) + 1
    if kind == "PERCENT_RANK":
        return len(before) / n if n else 0.0
    return (len(before) + len(peers) + 1) / (n + 1)


def hypothetical(dsadb, rng):
    checks = 0
    for sort_memory in (None, 2048):
        db = dsadb.connect(sort_memory=sort_memory) if sort_memory else dsadb.connect()
        db.execute("CREATE TABLE h (id INTEGER PRIMARY KEY, g INTEGER, x INTEGER, y VARCHAR(4), z DOUBLE PRECISION)")
        data = []
        for i in range(400):
            r = (i, rng.randint(0, 4), None if rng.random() < 0.15 else rng.randint(0, 9),
                 None if rng.random() < 0.15 else rng.choice(["a", "b", "c", "d"]),
                 None if rng.random() < 0.15 else rng.choice([0.5, 1.5, 2.5]))
            data.append(r)
        db.executemany("INSERT INTO h VALUES (?, ?, ?, ?, ?)", data)
        for trial in range(150):
            kind = rng.choice(["RANK", "DENSE_RANK", "PERCENT_RANK", "CUME_DIST"])
            columns = rng.sample([("x", 2, lambda: rng.choice([None, rng.randint(-1, 10)])),
                                  ("y", 3, lambda: rng.choice([None, "a", "b", "bb", "e"])),
                                  ("z", 4, lambda: rng.choice([None, 0.5, 1, 2.0, 3]))], rng.randint(1, 3))
            keys, hypo, order = [], [], []
            for name, index, make in columns:
                desc = rng.random() < 0.4
                nulls = rng.choice([None, True, False])
                nulls_first = (not desc) if nulls is None else nulls
                keys.append((desc, nulls_first))
                hypo.append(make())
                order.append(name + (" DESC" if desc else "") +
                             ("" if nulls is None else " NULLS FIRST" if nulls else " NULLS LAST"))
            literal = ", ".join("NULL" if v is None else "'%s'" % v if isinstance(v, str) else repr(v)
                                for v in hypo)
            where = rng.choice(["", " FILTER (WHERE id % 3 <> 0)"])
            sql = "SELECT g, %s(%s) WITHIN GROUP (ORDER BY %s)%s FROM h GROUP BY g" % (
                kind, literal, ", ".join(order), where)
            got = dict(db.execute(sql))
            for g in range(5):
                group = [[r[index] for _, index, _ in columns] for r in data
                         if r[1] == g and (not where or r[0] % 3 != 0)]
                want = hypothetical_model(group, hypo, keys, kind)
                assert abs(got[g] - want) < 1e-12, (sql, g, got[g], want)
            checks += 1
        # Global aggregates, empty groups and FILTER.
        assert db.execute("SELECT RANK(5) WITHIN GROUP (ORDER BY x), DENSE_RANK(5) WITHIN GROUP (ORDER BY x), "
                          "PERCENT_RANK(5) WITHIN GROUP (ORDER BY x), CUME_DIST(5) WITHIN GROUP (ORDER BY x) "
                          "FROM h WHERE id < 0") == [(1, 1, 0.0, 1.0)]
        raises(dsadb, db, "SELECT RANK(1, 2) WITHIN GROUP (ORDER BY x) FROM h", code=-4)
        raises(dsadb, db, "SELECT CUME_DIST(1) WITHIN GROUP (ORDER BY x, y) FROM h", code=-4)
        raises(dsadb, db, "SELECT RANK('a') WITHIN GROUP (ORDER BY x) FROM h", code=-5)
        raises(dsadb, db, "SELECT RANK(x) WITHIN GROUP (ORDER BY x) FROM h", code=-5)
        raises(dsadb, db, "SELECT RANK(1) FROM h", code=-4)
        raises(dsadb, db, "SELECT RANK(1) WITHIN GROUP (ORDER BY x) OVER () FROM h", code=-4)
        assert db.execute("SELECT RANK(?) WITHIN GROUP (ORDER BY x) FROM h WHERE id < 5", (100,)) == [(6,)]
        checks += 7
    return checks


def recursive_views(dsadb, rng):
    db = dsadb.connect()
    oracle = sqlite3.connect(":memory:")
    checks = 0
    for c in (db, oracle):
        c.execute("CREATE TABLE edge (a INTEGER, b INTEGER)")
    db.execute("CREATE RECURSIVE VIEW reach (src, dst) AS SELECT a, b FROM edge "
               "UNION SELECT r.src, e.b FROM reach AS r JOIN edge AS e ON r.dst = e.a")
    db.execute("CREATE RECURSIVE VIEW nums (n) AS SELECT 1 UNION ALL SELECT n + 1 FROM nums WHERE n < 50")
    for trial in range(15):
        for c in (db, oracle):
            c.execute("DELETE FROM edge")
        edges = {(rng.randint(0, 8), rng.randint(0, 8)) for _ in range(rng.randint(0, 14))}
        for e in edges:
            db.execute("INSERT INTO edge VALUES (?, ?)", e)
            oracle.execute("INSERT INTO edge VALUES (?, ?)", e)
        got = db.execute("SELECT src, dst FROM reach")
        want = oracle.execute("WITH RECURSIVE reach (src, dst) AS (SELECT a, b FROM edge UNION "
                              "SELECT r.src, e.b FROM reach AS r JOIN edge AS e ON r.dst = e.a) "
                              "SELECT src, dst FROM reach").fetchall()
        assert same(got, want), (edges, got, want)
        checks += 1
    assert db.execute("SELECT SUM(n), COUNT(*) FROM nums") == [(1275, 50)]
    db.execute("CREATE VIEW evens AS SELECT n FROM nums WHERE n % 2 = 0")
    assert db.execute("SELECT COUNT(*) FROM evens") == [(25,)]
    db.execute("CREATE OR REPLACE RECURSIVE VIEW nums (n) AS SELECT 1 UNION ALL SELECT n + 1 FROM nums WHERE n < 10")
    assert db.execute("SELECT COUNT(*) FROM evens") == [(5,)]
    raises(dsadb, db, "CREATE RECURSIVE VIEW v AS SELECT 1", code=-4, text="column list")
    raises(dsadb, db, "CREATE RECURSIVE VIEW v (n) AS SELECT 1 UNION ALL SELECT m + 1 FROM v", code=-7)
    db.execute("DROP VIEW evens")
    db.execute("DROP VIEW nums")
    raises(dsadb, db, "SELECT * FROM nums", code=-7)
    return checks + 6


def using_alias(dsadb, rng):
    db = dsadb.connect()
    oracle = sqlite3.connect(":memory:")
    checks = 0
    for c in (db, oracle):
        c.execute("CREATE TABLE l (k INTEGER, m INTEGER, a INTEGER)")
        c.execute("CREATE TABLE r (k INTEGER, m INTEGER, b INTEGER)")
    for trial in range(30):
        for c in (db, oracle):
            c.execute("DELETE FROM l")
            c.execute("DELETE FROM r")
        for table in ("l", "r"):
            for i in range(rng.randint(0, 7)):
                row = (rng.choice([None, 0, 1, 2, 3]), rng.choice([None, 0, 1]), i)
                db.execute("INSERT INTO %s VALUES (?, ?, ?)" % table, row)
                oracle.execute("INSERT INTO %s VALUES (?, ?, ?)" % table, row)
        kind = rng.choice(["JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"])
        keys = rng.choice([["k"], ["k", "m"], ["m"]])
        using = ", ".join(keys)
        got = db.execute("SELECT %s, a, b FROM l %s r USING (%s) AS j" % (
            ", ".join("j." + k for k in keys), kind, using))
        coalesced = ", ".join("COALESCE(l.%s, r.%s)" % (k, k) if kind in ("RIGHT JOIN", "FULL JOIN")
                              else "l." + k for k in keys)
        want = oracle.execute("SELECT %s, a, b FROM l %s r ON %s" % (
            coalesced, kind, " AND ".join("l.%s = r.%s" % (k, k) for k in keys))).fetchall()
        assert same(got, want), (kind, keys, got, want)
        assert same(db.execute("SELECT j.* FROM l %s r USING (%s) AS j" % (kind, using)),
                    [w[:len(keys)] for w in want])
        checks += 2
    raises(dsadb, db, "SELECT j.a FROM l JOIN r USING (k) AS j", code=-7)
    assert db.execute("SELECT COUNT(*) FROM l JOIN r USING (k) AS j WHERE j.k IS NOT NULL") == \
        db.execute("SELECT COUNT(*) FROM l JOIN r USING (k)")
    return checks + 2


def extended_case(dsadb, rng):
    db = dsadb.connect()
    oracle = sqlite3.connect(":memory:")
    checks = 0
    for c in (db, oracle):
        c.execute("CREATE TABLE e (id INTEGER PRIMARY KEY, x INTEGER, s VARCHAR(8))")
    for i in range(40):
        row = (i, None if rng.random() < 0.15 else rng.randint(-3, 12),
               None if rng.random() < 0.15 else rng.choice(["apple", "axe", "beta", "zed", "ab", ""]))
        db.execute("INSERT INTO e VALUES (?, ?, ?)", row)
        oracle.execute("INSERT INTO e VALUES (?, ?, ?)", row)

    def operand(subject):
        """One WHEN operand: (dsadb text, SQLite predicate on subject)."""
        if subject == "s":
            choice = rng.randrange(6)
            word = rng.choice(["'apple'", "'beta'", "'zed'", "''"])
            if choice == 0:
                return word, "s = " + word
            if choice == 1:
                p = rng.choice(["'a%'", "'%e%'", "'_e%'"])
                neg = rng.random() < 0.3
                return ("NOT " if neg else "") + "LIKE " + p, "s %sLIKE %s" % ("NOT " if neg else "", p)
            if choice == 2:
                return "IN ('axe', 'ab')", "s IN ('axe', 'ab')"
            if choice == 3:
                return "IS NULL", "s IS NULL"
            if choice == 4:
                return "> 'b'", "s > 'b'"
            return "IS NOT DISTINCT FROM " + word, "s IS " + word
        choice = rng.randrange(7)
        n = rng.randint(-2, 11)
        if choice == 0:
            return str(n), "%s = %d" % (subject, n)
        if choice == 1:
            op = rng.choice(["<", "<=", ">", ">=", "=", "<>"])
            return "%s %d" % (op, n), "%s %s %d" % (subject, op, n)
        if choice == 2:
            neg = rng.random() < 0.4
            m = n + rng.randint(0, 5)
            return ("%sBETWEEN %d AND %d" % ("NOT " if neg else "", n, m),
                    "%s %sBETWEEN %d AND %d" % (subject, "NOT " if neg else "", n, m))
        if choice == 3:
            neg = rng.random() < 0.4
            items = ", ".join(str(rng.randint(-2, 11)) for _ in range(rng.randint(1, 3)))
            return ("%sIN (%s)" % ("NOT " if neg else "", items),
                    "%s %sIN (%s)" % (subject, "NOT " if neg else "", items))
        if choice == 4:
            neg = rng.random() < 0.5
            return "IS %sNULL" % ("NOT " if neg else ""), "%s IS %sNULL" % (subject, "NOT " if neg else "")
        if choice == 5:
            return ("IS DISTINCT FROM %d" % n, "%s IS NOT %d" % (subject, n))
        return ("IN (SELECT x FROM e WHERE id < 5)", "%s IN (SELECT x FROM e WHERE id < 5)" % subject)

    for trial in range(700):
        subject = rng.choice(["x", "s", "x + 1", "x * 2 - id"])
        ours, theirs = [], []
        for arm in range(rng.randint(1, 4)):
            parts = [operand("s" if subject == "s" else "(%s)" % subject) for _ in range(rng.randint(1, 3))]
            result = "'r%d'" % arm
            ours.append("WHEN %s THEN %s" % (", ".join(p[0] for p in parts), result))
            theirs.append("WHEN %s THEN %s" % (" OR ".join("(%s)" % p[1] for p in parts), result))
        tail = " ELSE 'other'" if rng.random() < 0.6 else ""
        sql = "SELECT id, CASE %s %s%s END FROM e" % (subject, " ".join(ours), tail)
        lite = "SELECT id, CASE %s%s END FROM e" % (" ".join(theirs), tail)
        got = db.execute(sql)
        want = oracle.execute(lite).fetchall()
        assert same(got, want), (sql, lite)
        checks += 1
    # Grouping, windows, aggregates and nesting keep the operand.
    grouped = db.execute("SELECT x + 1, CASE x + 1 WHEN < 3 THEN x + 1 WHEN > 8 THEN 0 END, COUNT(*) "
                         "FROM e GROUP BY x + 1")
    want = oracle.execute("SELECT x + 1, CASE WHEN x + 1 < 3 THEN x + 1 WHEN x + 1 > 8 THEN 0 END, COUNT(*) "
                          "FROM e GROUP BY x + 1").fetchall()
    assert same(grouped, want), (grouped, want)
    got = db.execute("SELECT id, CASE ROW_NUMBER() OVER (ORDER BY id) WHEN <= 3 THEN 'top' WHEN 4, 5 THEN 'next' "
                     "END, CASE x WHEN > AVG(x) OVER () THEN 1 ELSE 0 END FROM e")
    want = oracle.execute("SELECT id, CASE WHEN ROW_NUMBER() OVER (ORDER BY id) <= 3 THEN 'top' "
                          "WHEN ROW_NUMBER() OVER (ORDER BY id) IN (4, 5) THEN 'next' END, "
                          "CASE WHEN x > AVG(x) OVER () THEN 1 ELSE 0 END FROM e").fetchall()
    assert same(got, want)
    got = db.execute("SELECT CASE COUNT(*) WHEN > 30 THEN 'many' ELSE 'few' END, "
                     "CASE x WHEN < CASE s WHEN LIKE 'a%' THEN 5 ELSE 0 END THEN 'lt' WHEN > 7 THEN 'gt' "
                     "WHEN IN (CASE s WHEN 'zed' THEN 6 END, 2) THEN 'in' END FROM e GROUP BY x, s")
    want = oracle.execute("SELECT CASE WHEN COUNT(*) > 30 THEN 'many' ELSE 'few' END, CASE WHEN x < "
                          "CASE WHEN s LIKE 'a%' THEN 5 ELSE 0 END THEN 'lt' WHEN x > 7 THEN 'gt' "
                          "WHEN x IN (CASE WHEN s = 'zed' THEN 6 END, 2) THEN 'in' END "
                          "FROM e GROUP BY x, s").fetchall()
    assert same(got, want), (got, want)
    raises(dsadb, db, "SELECT CASE x WHEN LIKE 'a' THEN 1 END FROM e", code=-5)
    raises(dsadb, db, "SELECT CASE x WHEN < 1 THEN 1 ELSE 'a' END FROM e", code=-5)
    raises(dsadb, db, "SELECT CASE x WHEN 1, THEN 1 END FROM e", code=-4)
    return checks + 6


def similar_piece(rng, depth=0):
    """A random SIMILAR pattern piece and the matching Python regex."""
    choice = rng.randrange(8 if depth < 2 else 5)
    if choice == 0:
        return "%", ".*"
    if choice == 1:
        return "_", "."
    if choice == 2:
        c = rng.choice("abc")
        return c, c
    if choice == 3:
        return "[ab]", "[ab]"
    if choice == 4:
        return "#%", "%"
    inner = similar_piece(rng, depth + 1)
    if choice == 5:
        q = rng.choice(["*", "+", "?"])
        return "(" + inner[0] + ")" + q, "(?:" + inner[1] + ")" + q
    if choice == 6:
        other = similar_piece(rng, depth + 1)
        return "(" + inner[0] + "|" + other[0] + ")", "(?:" + inner[1] + "|" + other[1] + ")"
    other = similar_piece(rng, depth + 1)
    return inner[0] + other[0], inner[1] + other[1]


def similar_substring(dsadb, rng):
    db = dsadb.connect()
    checks = 0
    for trial in range(1200):
        parts = []
        for k in range(3):
            pieces = [similar_piece(rng) for _ in range(rng.randint(0, 2))]
            parts.append(("".join(p[0] for p in pieces), "".join(p[1] for p in pieces)))
        pattern = parts[0][0] + '#"' + parts[1][0] + '#"' + parts[2][0]
        text = "".join(rng.choice("abc%") for _ in range(rng.randint(0, 7)))
        r1, r2, r3 = (re.compile("(?s:" + p[1] + r")\Z") for p in parts)
        whole = re.compile("(?s:(?:" + parts[0][1] + ")(?:" + parts[1][1] + ")(?:" + parts[2][1] + r"))\Z")
        rest = re.compile("(?s:(?:" + parts[1][1] + ")(?:" + parts[2][1] + r"))\Z")
        want = None
        if whole.match(text):
            for i in range(len(text) + 1):
                if r1.match(text[:i]) and rest.match(text[i:]):
                    break
            for j in range(len(text), i - 1, -1):
                if r3.match(text[j:]) and r2.match(text[i:j]):
                    want = text[i:j]
                    break
        got = db.execute("SELECT SUBSTRING(? SIMILAR ? ESCAPE '#')", (text, pattern))
        assert got == [(want,)], (text, pattern, got, want)
        checks += 1
    assert db.execute("SELECT SUBSTRING('foobar' SIMILAR '%#\"o_b#\"%' ESCAPE '#'), "
                      "SUBSTRING('foobar' SIMILAR '#\"o_b#\"%' ESCAPE '#'), "
                      "SUBSTRING(NULL SIMILAR '#\"a#\"' ESCAPE '#')") == [("oob", None, None)]
    # An escaped escape character before a quote is no separator.
    assert db.execute("SELECT SUBSTRING('a#\"xyz' SIMILAR '#\"a##\"#\"%' ESCAPE '#')") == [('a#"',)]
    raises(dsadb, db, "SELECT SUBSTRING('abc' SIMILAR 'a#\"b' ESCAPE '#')", code=-6)
    raises(dsadb, db, "SELECT SUBSTRING('abc' SIMILAR '#\"a#\"#\"b#\"' ESCAPE '#')", code=-6)
    raises(dsadb, db, "SELECT SUBSTRING('abc' SIMILAR '#\"a#\"' ESCAPE '##')", code=-6)
    raises(dsadb, db, "SELECT SUBSTRING('abc' SIMILAR '(#\"a)#\"bc' ESCAPE '#')", code=-4)
    return checks + 5


def length_units(dsadb, rng):
    db = dsadb.connect()
    checks = 0
    alphabet = ["a", "b", "é", "€", "𝄞", "z"]
    for trial in range(300):
        text = "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 6)))
        raw = text.encode()
        needle = rng.choice(alphabet + ["", "ab"])
        got = db.execute("SELECT CHAR_LENGTH(? USING OCTETS), CHARACTER_LENGTH(? USING CHARACTERS), "
                         "POSITION(? IN ? USING OCTETS), POSITION(? IN ? USING CHARACTERS)",
                         (text, text, needle, text, needle, text))
        at = raw.find(needle.encode())
        want = (len(raw), len(text), at + 1 if at >= 0 else 0, text.find(needle) + 1 if needle in text else 0)
        if needle == "":
            want = want[:2] + (1, 1)
        assert got == [want], (text, needle, got, want)
        start, length = rng.randint(-1, len(raw) + 1), rng.randint(0, len(raw) + 1)
        lo = max(start - 1, 0)
        hi = min(max(start - 1 + length, 0), len(raw))
        lo = min(lo, len(raw))
        def boundary(k):
            return k >= len(raw) or (raw[k] & 0xC0) != 0x80
        try:
            got = db.execute("SELECT SUBSTRING(? FROM ? FOR ? USING OCTETS)", (text, start, length))
            assert boundary(lo) and boundary(max(hi, lo)), (text, start, length, got)
            assert got == [(raw[lo:max(hi, lo)].decode(),)], (text, start, length, got)
        except dsadb.Error as e:
            assert e.code == -6 and not (boundary(lo) and boundary(max(hi, lo))), (text, start, length, e)
        if start >= 1:
            s = min(start - 1, len(raw))
            e_ = min(s + length, len(raw))
            try:
                got = db.execute("SELECT OVERLAY(? PLACING 'XY' FROM ? FOR ? USING OCTETS)", (text, start, length))
                assert boundary(s) and boundary(e_)
                assert got == [((raw[:s] + b"XY" + raw[e_:]).decode(),)], (text, start, length, got)
            except dsadb.Error as e:
                assert e.code == -6 and not (boundary(s) and boundary(e_)), (text, start, length, e)
        checks += 1
    assert db.execute("SELECT SUBSTRING('héllo' FROM 2 FOR 2 USING CHARACTERS), "
                      "OVERLAY('héllo' PLACING 'XY' FROM 2 FOR 1 USING CHARACTERS)") == [("él", "hXYllo")]
    # Without FOR, OVERLAY replaces as many units as it places.
    assert db.execute("SELECT OVERLAY('abcdef' PLACING 'é' FROM 2 USING OCTETS), "
                      "OVERLAY('abcdef' PLACING 'é' FROM 2 USING CHARACTERS)") == [("aédef", "aécdef")]
    return checks + 2


def delta_names(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)")
    assert db.execute("SELECT t.id, v FROM NEW TABLE (INSERT INTO t VALUES (1, 10), (2, 20))") == [(1, 10), (2, 20)]
    assert db.execute("SELECT id FROM FINAL TABLE (UPDATE t SET v = v + 1 WHERE id = 2)") == [(2,)]
    assert db.execute("SELECT d.v FROM OLD TABLE (DELETE FROM t WHERE id = 1) AS d") == [(10,)]
    return 3


def main():
    dsadb = load(sys.argv[1])
    cli = sys.argv[2]
    rng = random.Random(870)
    counts = [
        ("lexical", lexical(dsadb, cli)),
        ("rows", rows(dsadb, rng)),
        ("assignments", assignments(dsadb, rng)),
        ("scalars", scalars(dsadb)),
        ("nth from last", nth_from_last(dsadb, rng)),
        ("hypothetical", hypothetical(dsadb, rng)),
        ("recursive views", recursive_views(dsadb, rng)),
        ("using alias", using_alias(dsadb, rng)),
        ("extended case", extended_case(dsadb, rng)),
        ("similar substring", similar_substring(dsadb, rng)),
        ("length units", length_units(dsadb, rng)),
        ("delta names", delta_names(dsadb)),
    ]
    print("syntax extras: " + ", ".join("%d %s" % (n, name) for name, n in counts))


if __name__ == "__main__":
    main()
