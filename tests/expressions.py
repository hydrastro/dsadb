"""INTEGER expressions with CASE, simple CASE, COALESCE and NULLIF, random
and nested, compared with SQLite row by row, aggregated (SUM, COUNT, MIN,
MAX) and as filters. The register code runs them without jumps where it
can; this checks that NULLs, parameters and the order of WHENs give the
general interpreter's results. A second table holds values at the edges
of INTEGER: there DSADB must agree whenever it does not report an
overflow (SQLite widens to 64 bits instead)."""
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
COUNT = int(sys.argv[2]) if len(sys.argv) > 2 else 3000

LEAVES = ["a", "b", "c", "0", "1", "-2", "NULL", "?", "(a % 3)", "(c * 2)", "(b - a)", "NULLIF(a, c)"]
COMPARISONS = ["=", "<>", "<", "<=", ">", ">="]


def expression(rng, depth=0):
    kind = rng.randrange(6) if depth < 2 else 0 if depth > 3 else rng.randrange(2)
    if kind == 0:
        return rng.choice(LEAVES)
    if kind == 1:
        return "(%s %s %s)" % (expression(rng, depth + 1), rng.choice("+-*"), expression(rng, depth + 1))
    if kind == 2:
        whens = " ".join("WHEN %s %s %s THEN %s" % (expression(rng, depth + 1), rng.choice(COMPARISONS),
                                                    expression(rng, depth + 1), expression(rng, depth + 1))
                         for _ in range(rng.randrange(1, 4)))
        if rng.random() < 0.8:
            return "(CASE %s ELSE %s END)" % (whens, expression(rng, depth + 1))
        return "(CASE %s END)" % whens
    if kind == 3:
        whens = " ".join("WHEN %s THEN %s" % (rng.choice(["0", "1", "2", "c", "a", "NULL"]),
                                              expression(rng, depth + 1)) for _ in range(rng.randrange(1, 4)))
        return "(CASE %s %s ELSE %s END)" % (expression(rng, depth + 1), whens, expression(rng, depth + 1))
    if kind == 4:
        return "COALESCE(%s)" % ", ".join(expression(rng, depth + 1) for _ in range(rng.randrange(2, 5)))
    return "NULLIF(%s, %s)" % (expression(rng, depth + 1), expression(rng, depth + 1))


def normalize(rows):
    return [tuple(None if v is None else int(v) for v in row) for row in rows]


def run(connection, sql, params):
    try:
        if isinstance(connection, sqlite3.Connection):
            return normalize(connection.execute(sql, params).fetchall()), None
        return normalize(connection.execute(sql, params)), None
    except Exception as error:   # noqa: BLE001 - either side may reject a statement
        return None, error


def check(seed, edges):
    rng = random.Random(seed)
    db = dsadb.connect()
    lite = sqlite3.connect(":memory:")
    for connection in (db, lite):
        connection.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c INTEGER NOT NULL)")
    rows = []
    for i in range(300):
        b = rng.choice([None, rng.randrange(-3, 4)])
        if edges and i % 50 == 7:
            b = rng.choice([2147483647, -2147483648])
        rows.append((i, rng.choice([None, rng.randrange(-5, 6)]), b, rng.randrange(-4, 5)))
    db.executemany("INSERT INTO t VALUES (?, ?, ?, ?)", rows)
    lite.executemany("INSERT INTO t VALUES (?, ?, ?, ?)", rows)
    agreed = overflows = 0
    for _ in range(COUNT):
        text = expression(rng)
        params = (rng.randrange(-3, 4),) * text.count("?")
        for sql, values in (("SELECT id, %s FROM t ORDER BY id" % text, params),
                            ("SELECT SUM(%s), COUNT(%s), MIN(%s), MAX(%s) FROM t" % ((text,) * 4), params * 4),
                            ("SELECT COUNT(*) FROM t WHERE (%s) > 0" % text, params)):
            want, lite_error = run(lite, sql, values)
            got, error = run(db, sql, values)
            if error is not None and "node limit" in str(error):
                continue           # four copies of a large expression: over DSADB's statement limit
            if error is not None:
                if "integer out of range" in str(error) or "integer aggregate overflow" in str(error) or \
                        "INTEGER range" in str(error):
                    if not edges and lite_error is None and "SUM" not in sql:
                        raise SystemExit("unexpected overflow: %s %r" % (sql, values))
                    overflows += 1
                    continue
                raise SystemExit("error %s: %s %r" % (error, sql, values))
            if lite_error is not None:
                raise SystemExit("SQLite failed where DSADB did not: %s %s" % (lite_error, sql))
            if got != want:
                diff = [(w, g) for w, g in zip(want, got) if w != g][:3]
                raise SystemExit("MISMATCH %s %r: %s" % (sql, values, diff))
            agreed += 1
    return agreed, overflows


plain, _ = check(2026, False)
edged, overflows = check(4052, True)
print("expressions: %d statements agree with SQLite, %d more near the INTEGER edges (%d overflow as "
      "the standard requires)" % (plain, edged, overflows))
