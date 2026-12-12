#!/usr/bin/env python3
"""The match predicate: row MATCH [UNIQUE] [SIMPLE | PARTIAL | FULL] (query).

Random rows of one to three INTEGER values, NULLs included, are matched
against random tables with NULLs and duplicate rows, plain and correlated,
in SELECT lists and WHERE clauses. Each result is compared with a Python
model of SQL:2023 8.13 and with SQLite, where the predicate is written out
with CASE and a counting subquery. The predicate is never unknown. Fixed
cases cover syntax, errors and predicate subqueries whose select lists
repeat a name."""
import random
import sqlite3
import sys

from windows import Engine

KINDS = ["SIMPLE", "PARTIAL", "FULL"]


def model(row, table, kind, unique):
    nulls = sum(v is None for v in row)
    if kind == "SIMPLE" and nulls:
        return True
    if kind != "SIMPLE" and nulls == len(row):
        return True
    if kind == "FULL" and nulls:
        return False
    matches = sum(all(v is None or (t is not None and t == v) for v, t in zip(row, other)) for other in table)
    return matches == 1 if unique else matches >= 1


def literal(v):
    return "NULL" if v is None else str(v)


def written_out(operands, columns, source, kind, unique):
    """The predicate for SQLite: CASE over the row's NULLs and a count."""
    any_null = " OR ".join("%s IS NULL" % o for o in operands)
    all_null = " AND ".join("%s IS NULL" % o for o in operands)
    if kind == "PARTIAL":
        cond = " AND ".join("(%s IS NULL OR m.%s = %s)" % (o, c, o) for o, c in zip(operands, columns))
    else:
        cond = " AND ".join("m.%s = %s" % (c, o) for o, c in zip(operands, columns))
    count = "(SELECT COUNT(*) FROM (%s) AS m WHERE %s) %s" % (source, cond, "= 1" if unique else ">= 1")
    if kind == "SIMPLE":
        return "CASE WHEN %s THEN 1 ELSE %s END" % (any_null, count)
    if kind == "PARTIAL":
        return "CASE WHEN %s THEN 1 ELSE %s END" % (all_null, count)
    return "CASE WHEN %s THEN 1 WHEN %s THEN 0 ELSE %s END" % (all_null, any_null, count)


def value(rng):
    return None if rng.random() < 0.25 else rng.randint(0, 3)


def predicate(width, operands, kind, unique, source, spelled):
    row = operands[0] if width == 1 and rng_bool(spelled) else "(%s)" % ", ".join(operands)
    words = ["MATCH"]
    if unique:
        words.append("UNIQUE")
    if kind != "SIMPLE" or spelled & 2:
        words.append(kind)
    return "%s %s (%s)" % (row, " ".join(words), source)


def rng_bool(bits):
    return bits & 1 == 1


def run(engine, rng):
    lite = sqlite3.connect(":memory:")
    checked = 0
    for round_ in range(150):
        width = rng.randint(1, 3)
        cols = ["c%d" % i for i in range(width)]
        rows = [tuple(value(rng) for _ in cols) for _ in range(rng.randint(0, 7))]
        rows += [rng.choice(rows) for _ in range(rng.randint(0, 2))] if rows else []
        for db in (engine, None):
            ddl = ["DROP TABLE IF EXISTS q", "DROP TABLE IF EXISTS o",
                   "CREATE TABLE q (id INTEGER PRIMARY KEY, %s)" % ", ".join("%s INTEGER" % c for c in cols),
                   "CREATE TABLE o (id INTEGER PRIMARY KEY, %s)" % ", ".join("%s INTEGER" % c for c in cols)]
            ddl += ["INSERT INTO q VALUES (%d, %s)" % (i + 1, ", ".join(literal(v) for v in r))
                    for i, r in enumerate(rows)]
            outer = [tuple(value(rng) if rng.random() < 0.6 else (rng.choice(rows)[j] if rows else None)
                           for j in range(width)) for _ in range(6)] if db is engine else outer
            ddl += ["INSERT INTO o VALUES (%d, %s)" % (i + 1, ", ".join(literal(v) for v in r))
                    for i, r in enumerate(outer)]
            for sql in ddl:
                if db is engine:
                    assert engine.run(sql) == [], sql
                else:
                    lite.execute(sql)
        source = "SELECT %s FROM q" % ", ".join(cols)
        for kind in KINDS:
            for unique in (False, True):
                spelled = rng.randint(0, 3)
                # Literal rows.
                row = tuple(value(rng) for _ in cols)
                sql = "SELECT " + predicate(width, [literal(v) for v in row], kind, unique, source, spelled)
                got = engine.run(sql)
                expected = model(row, rows, kind, unique)
                assert got == [(expected,)], (sql, got, expected, rows)
                lite_sql = "SELECT " + written_out([literal(v) for v in row], cols, source, kind, unique)
                assert bool(lite.execute(lite_sql).fetchone()[0]) == expected, (lite_sql, expected)
                # Correlated: the outer table's columns against the query, in
                # the select list and in WHERE.
                operands = ["o.%s" % c for c in cols]
                corr = source + " WHERE q.id <> o.id" if rng.random() < 0.5 else source
                pred = predicate(width, operands, kind, unique, corr, spelled)
                got = engine.run("SELECT id, %s FROM o ORDER BY id" % pred)
                want = [(i + 1, model(r, [x for k, x in enumerate(rows) if "<>" not in corr or k != i],
                                      kind, unique)) for i, r in enumerate(outer)]
                assert got == want, (pred, got, want, rows, outer)
                lite_rows = lite.execute("SELECT id, %s FROM o ORDER BY id" %
                                         written_out(operands, cols, corr, kind, unique)).fetchall()
                assert [(i, bool(v)) for i, v in lite_rows] == want, (pred, lite_rows, want)
                got = engine.run("SELECT id FROM o WHERE NOT %s ORDER BY id" % pred)
                assert got == [(i,) for i, v in want if not v], (pred, got)
                checked += 3
    return checked


def fixed(engine):
    cases = [
        ("CREATE TABLE t (a INTEGER, b INTEGER)", []),
        ("INSERT INTO t VALUES (1, 1), (1, 2), (2, NULL), (3, 3), (3, 3)", []),
        ("SELECT 1 MATCH (SELECT a FROM t), 5 MATCH (SELECT a FROM t), NULL MATCH (SELECT a FROM t)",
         [(True, False, True)]),
        ("SELECT (3, 3) MATCH UNIQUE (SELECT a, b FROM t), (1, 2) MATCH UNIQUE FULL (SELECT a, b FROM t)",
         [(False, True)]),
        ("SELECT (1, NULL) MATCH UNIQUE PARTIAL (SELECT a, b FROM t), "
         "(2, NULL) MATCH UNIQUE PARTIAL (SELECT a, b FROM t)", [(False, True)]),
        ("SELECT (1, 2) MATCH (VALUES (1, 2), (3, 4)), 4 MATCH SIMPLE (VALUES (1), (2))", [(True, False)]),
        ("SELECT (1, 2) MATCH FULL (SELECT 1, 2)", [(True,)]),
        ("SELECT (1, 2) IN (SELECT 1, 2), UNIQUE (SELECT 1, 1)", [(True, True)]),
        ("SELECT a match FROM t WHERE b = 2", [(1,)]),
        ("SELECT CASE WHEN (a, b) MATCH FULL (SELECT a, b FROM t WHERE b > 1) THEN 'y' ELSE 'n' END "
         "FROM t ORDER BY a, b", [("n",), ("y",), ("n",), ("y",), ("y",)]),
        ("SELECT 1 MATCH (SELECT a, b FROM t)", -5),
        ("SELECT (1, 2) MATCH (SELECT a FROM t)", -5),
        ("SELECT 'x' MATCH (SELECT a FROM t)", -5),
        ("SELECT 1 MATCH (1, 2)", (-4, "MATCH needs a table subquery")),
        ("SELECT 1 + 1 MATCH (SELECT a FROM t), 2 * 2 MATCH (SELECT a FROM t)", [(True, False)]),
        ("SELECT 1 MATCH UNIQUE", -4),
        # A CHECK may use MATCH over another table (F671).
        ("CREATE TABLE c (x INTEGER CHECK (x MATCH (SELECT a FROM t)))", []),
        ("INSERT INTO c VALUES (NULL), ((SELECT MIN(a) FROM t))", []),
        ("INSERT INTO c VALUES (-12345)", -8),
    ]
    for sql, expected in cases:
        got = engine.run(sql)
        if isinstance(expected, int):
            assert isinstance(got, tuple) and got[1] == expected, (sql, got)
        elif isinstance(expected, tuple):
            assert isinstance(got, tuple) and got[1] == expected[0] and expected[1] in got[2], (sql, got)
        else:
            assert got == expected, (sql, got, expected)
    return len(cases)


def main(path):
    engine = Engine(path)
    count = fixed(engine)
    checked = run(engine, random.Random(8130))
    print("MATCH predicate checks passed: %d random predicates, %d fixed cases" % (checked, count))


if __name__ == "__main__":
    main(sys.argv[1])
