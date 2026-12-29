#!/usr/bin/env python3
"""IN lists of constants: the fast predicate searches its literals,
sorted once, and the column mirror keys them (a table of keys within a
span, a sorted list past it, a dictionary's codes for TEXT).

Random x IN (...) and x NOT IN (...) of INTEGER and TEXT literals, with
repeats, NULLs and parameters among them, alone or under AND, OR and NOT
beside other comparisons, must return what the interpreter returns for
the same predicate (kept from the fast path by a CASE around it), what
sqlite3 returns where its rules are SQL's, and the same aggregates with
the column mirror on and off. CHAR, collated, BIGINT and DOUBLE columns
and values of another type than the list's go to the interpreter.

Usage: in_lists.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import random
import sqlite3
import sys

CHECKS = [0]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


SCHEMA = ("CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, s TEXT, c CHAR(4), "
          "n TEXT COLLATE \"nocase\", w BIGINT, x DOUBLE PRECISION)")


def row(i, rng):
    def maybe(v):
        return None if rng.random() < 0.08 else v
    word = rng.choice(("ab", "cd", "x", "", "zz", "Ab", "ab ", "q%d" % rng.randint(0, 30)))
    return (i, maybe(rng.randint(-40, 40)), maybe(rng.randint(0, 200000) * rng.choice((1, -1, 9973))),
            maybe(word), maybe(word[:4]), maybe(word), maybe(rng.randint(-40, 40)),
            maybe(rng.randint(-40, 40) / 2))


def items(rng, column):
    count = rng.choice((1, 2, 3, 5, 8, 9, 16, 30, 40))
    out = []
    for _ in range(count):
        r = rng.random()
        if r < 0.06:
            out.append("NULL")
        elif column in ("a", "w"):
            out.append(str(rng.randint(-45, 45)))
        elif column == "b":
            out.append(str(rng.choice((rng.randint(0, 200000), rng.randint(-2000000000, 2000000000)))))
        elif column == "x":
            out.append(rng.choice((str(rng.randint(-40, 40)), "%d.5" % rng.randint(-20, 20))))
        else:
            out.append("'%s'" % rng.choice(("ab", "cd", "x", "", "zz", "Ab", "ab ", "q%d" % rng.randint(0, 35),
                                             "nosuch")))
    return out


def outcome(db, sql, args=()):
    """Rows, or the error's status: the same either way."""
    try:
        return db.execute(sql, args)
    except Exception as e:
        return ("error", getattr(e, "status", str(e)))


def predicate(rng):
    column = rng.choice(("a", "a", "b", "s", "s", "c", "n", "w", "x"))
    listed = items(rng, column)
    term = "%s %sIN (%s)" % (column, "NOT " if rng.random() < 0.3 else "", ", ".join(listed))
    if rng.random() < 0.15:
        # A constant on the left: a parameter or a literal.
        term = "%s IN (%s)" % (rng.choice(("'ab'" if column in ("s", "c", "n") else "3", "NULL")), ", ".join(listed))
    shape = rng.random()
    if shape < 0.45:
        return term, term, column
    other = rng.choice(("a > %d" % rng.randint(-40, 40), "b < 100000", "s = 'ab'", "a IS NULL",
                        "a IN (%s)" % ", ".join(items(rng, "a"))))
    if shape < 0.7:
        return "%s AND %s" % (term, other), term, column
    if shape < 0.9:
        return "%s OR %s" % (term, other), term, column
    return "NOT (%s AND %s)" % (term, other), term, column


def interpreted(where):
    """The same predicate, kept from the fast terms by a CASE."""
    return "CASE WHEN id IS NOT NULL THEN (%s) END" % where


def main():
    dsadb = load(sys.argv[1])
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 600
    rng = random.Random(8831)
    db = dsadb.connect()
    ref = sqlite3.connect(":memory:")
    db.execute(SCHEMA)
    ref.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, s TEXT, c TEXT, n TEXT, w INTEGER, "
                "x REAL)")
    rows = [row(i, rng) for i in range(1, 1201)]
    db.executemany("INSERT INTO t VALUES(?,?,?,?,?,?,?,?)", rows)
    ref.executemany("INSERT INTO t VALUES(?,?,?,?,?,?,?,?)", rows)
    for k in range(count):
        where, term, column = predicate(rng)
        sql = "SELECT id FROM t WHERE %s" % where
        got = sorted(db.execute(sql))
        check(got, sorted(db.execute("SELECT id FROM t WHERE %s" % interpreted(where))), ("interpreted", where))
        if column in ("a", "b", "s", "w") and not term.startswith("'ab'"):
            # sqlite3 compares these as SQL does (no CHAR, collation or
            # mixed numbers among them).
            check(got, sorted(ref.execute(sql).fetchall()), ("sqlite3", where))
        # The value of the IN itself, three-valued, in the select list.
        sql = "SELECT id, %s FROM t ORDER BY id" % term
        check(db.execute(sql), db.execute("SELECT id, CASE WHEN id > 0 THEN (%s) END FROM t ORDER BY id" % term),
              ("value", term))
        # Aggregates with the column mirror and without.
        sql = "SELECT count(*), sum(a), min(b), max(a) FROM t WHERE %s" % where
        db.execute("SET columnar_scans = on")
        on = db.execute(sql)
        db.execute("SET columnar_scans = off")
        check(on, db.execute(sql), ("mirror", where))
        db.execute("SET columnar_scans = on")
    # Parameters among the items, and as the left side.
    for k in range(200):
        values = [rng.choice((None, rng.randint(-45, 45))) for _ in range(rng.randint(1, 12))]
        marks = ", ".join("?" for _ in values)
        for sql in ("SELECT count(*), sum(b) FROM t WHERE a IN (%s)" % marks,
                    "SELECT count(*) FROM t WHERE a NOT IN (%s)" % marks):
            want = db.execute(sql.replace("WHERE ", "WHERE CASE WHEN id > 0 THEN (") + ") END", values)
            check(db.execute(sql, values), want, (sql, values))
            db.execute("SET columnar_scans = off")
            check(db.execute(sql, values), want, ("rows", sql, values))
            db.execute("SET columnar_scans = on")
        left = rng.choice((None, 3, "ab", 2.5))
        sql = "SELECT count(*) FROM t WHERE ? IN (1, 2, 3, 4, 5, 6, 7, 8, 9, 10)"
        check(outcome(db, sql, (left,)),
              outcome(db, sql.replace("WHERE ", "WHERE CASE WHEN id > 0 THEN (") + ") END", (left,)), (sql, left))
    # The mirror answers an IN list, of INTEGERs and of TEXTs.
    for sql in ("SELECT count(*), sum(b) FROM t WHERE a IN (1, 5, 9, 13, 17, 21, 25, 29, 33, NULL)",
                "SELECT count(*), sum(b) FROM t WHERE b IN (5, 100000, 2000000000, -9973)",
                "SELECT count(*), max(a) FROM t WHERE s IN ('ab', 'zz', 'nosuch') AND a NOT IN (3, 4)"):
        check("COLUMN MIRROR" in db.execute("EXPLAIN ANALYZE " + sql)[0][0], True, ("mirror used", sql))
    # Writes after a query keep the mirror and the sorted list right.
    for k in range(40):
        db.execute("UPDATE t SET a = ?, s = ? WHERE id = ?", (rng.randint(-45, 45), rng.choice(("ab", "zz", None)),
                                                            rng.randint(1, 1200)))
        sql = "SELECT count(*), sum(id) FROM t WHERE a IN (1, 5, 9, 13, 17, 21, 25, 29, 33) OR s IN ('zz', 'q3')"
        db.execute("SET columnar_scans = off")
        want = db.execute(sql)
        db.execute("SET columnar_scans = on")
        check(db.execute(sql), want, ("after a write", k))
    print("IN lists: %d checks passed" % CHECKS[0])


main()
