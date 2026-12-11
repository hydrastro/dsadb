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
              "sorts": sorting(dsadb, rng)}
    with tempfile.TemporaryDirectory() as folder:
        counts["paged reads"] = paged(dsadb, binary, rng, folder)
    print("fast paths: " + ", ".join(f"{v} {k}" for k, v in counts.items()))


if __name__ == "__main__":
    main()
