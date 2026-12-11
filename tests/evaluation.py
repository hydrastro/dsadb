#!/usr/bin/env python3
"""Expression evaluation paths of 0.89.0.

* INTEGER programs: arithmetic, comparisons and logic over INTEGER and
  BOOLEAN values run on machine integers. Random expressions with NULLs,
  extreme values, overflows and divisions by zero must give exactly what
  the general interpreter gives: the same values, or the same error. A
  CAST of each column keeps the general interpreter for the reference.
  Small values without errors are also compared with SQLite.
* Computed join keys: an equality between a right column and an
  expression of earlier columns probes the right input's hash or primary
  key with the expression's value. Random joins, semi joins (EXISTS) and
  anti joins (NOT EXISTS) are compared with SQLite.

Usage: evaluation.py DSADB_MODULE.so
"""
import importlib.util
import random
import sqlite3
import sys

EXPRESSIONS = 5000
JOINS = 900
EXTREMES = [None, 0, 1, -1, 2, -2, 7, -7, 46341, -46341, 2147483647, -2147483647, -2147483648]


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def integer_expression(rng, depth, small, params):
    """(DSADB text, reference text): the reference CASTs every column."""
    if depth <= 0 or rng.random() < 0.25:
        r = rng.random()
        if r < 0.55:
            c = rng.choice("abc")
            return c, "CAST(%s AS INTEGER)" % c
        if r < 0.75 and not small:
            v = rng.choice(EXTREMES[1:])
            return str(v) if v >= 0 else "(%d)" % v, str(v) if v >= 0 else "(%d)" % v
        if r < 0.85:
            v = rng.choice([None, rng.randrange(-9, 10)])
            params.append(v)
            return "?", "?"
        v = rng.randrange(-20, 21)
        return str(v) if v >= 0 else "(%d)" % v, str(v) if v >= 0 else "(%d)" % v
    kind = rng.randrange(11)
    if kind == 9:
        # CASE: searched or simple, with or without ELSE.
        arms = rng.randrange(1, 4)
        ours, ref = [], []
        simple = rng.random() < 0.4
        if simple:
            subject = integer_expression(rng, depth - 1, small, params)
            ours.append("CASE %s" % subject[0])
            ref.append("CASE %s" % subject[1])
        else:
            ours.append("CASE")
            ref.append("CASE")
        for _ in range(arms):
            when = integer_expression(rng, depth - 1, small, params) if simple else \
                boolean_expression(rng, depth - 1, small, params)
            then = integer_expression(rng, depth - 1, small, params)
            ours.append("WHEN %s THEN %s" % (when[0], then[0]))
            ref.append("WHEN %s THEN %s" % (when[1], then[1]))
        if rng.random() < 0.7:
            other = integer_expression(rng, depth - 1, small, params)
            ours.append("ELSE %s" % other[0])
            ref.append("ELSE %s" % other[1])
        return "(%s END)" % " ".join(ours), "(%s END)" % " ".join(ref)
    if kind == 10:
        args = [integer_expression(rng, depth - 1, small, params) for _ in range(rng.randrange(1, 4))]
        return ("COALESCE(%s)" % ", ".join(a[0] for a in args), "COALESCE(%s)" % ", ".join(a[1] for a in args))
    if kind <= 4:
        op = rng.choice(["+", "-", "*", "/", "%"] if not small else ["+", "-", "*"])
        a = integer_expression(rng, depth - 1, small, params)
        b = integer_expression(rng, depth - 1, small, params)
        return "(%s %s %s)" % (a[0], op, b[0]), "(%s %s %s)" % (a[1], op, b[1])
    if kind == 5:
        a = integer_expression(rng, depth - 1, small, params)
        return "(- %s)" % a[0], "(- %s)" % a[1]
    if kind == 6 and not small:
        a = integer_expression(rng, depth - 1, small, params)
        return "ABS(%s)" % a[0], "ABS(%s)" % a[1]
    if kind == 7 and not small:
        a = integer_expression(rng, depth - 1, small, params)
        b = integer_expression(rng, depth - 1, small, params)
        f = rng.choice(["MOD", "NULLIF"])
        return "%s(%s, %s)" % (f, a[0], b[0]), "%s(%s, %s)" % (f, a[1], b[1])
    a = integer_expression(rng, depth - 1, small, params)
    b = integer_expression(rng, depth - 1, small, params)
    return "(%s + %s)" % (a[0], b[0]), "(%s + %s)" % (a[1], b[1])


def boolean_expression(rng, depth, small, params):
    kind = rng.randrange(7)
    if depth <= 0 or kind <= 2:
        a = integer_expression(rng, 2, small, params)
        b = integer_expression(rng, 2, small, params)
        op = rng.choice(["=", "<>", "<", "<=", ">", ">="])
        return "(%s %s %s)" % (a[0], op, b[0]), "(%s %s %s)" % (a[1], op, b[1])
    if kind == 3:
        a = boolean_expression(rng, depth - 1, small, params)
        return "(NOT %s)" % a[0], "(NOT %s)" % a[1]
    if kind == 4 and not small:
        a = rng.choice([boolean_expression(rng, depth - 1, small, params),
                        integer_expression(rng, 1, small, params)])
        test = rng.choice(["IS NULL", "IS NOT NULL"])
        if rng.random() < 0.5:
            a = boolean_expression(rng, depth - 1, small, params)
            test = rng.choice(["IS NULL", "IS NOT NULL", "IS TRUE", "IS FALSE", "IS UNKNOWN",
                               "IS NOT TRUE", "IS NOT FALSE", "IS NOT UNKNOWN"])
        return "(%s %s)" % (a[0], test), "(%s %s)" % (a[1], test)
    a = boolean_expression(rng, depth - 1, small, params)
    b = boolean_expression(rng, depth - 1, small, params)
    op = rng.choice(["AND", "OR"])
    return "(%s %s %s)" % (a[0], op, b[0]), "(%s %s %s)" % (a[1], op, b[1])


def outcome(db, sql, params):
    """Rows with each value's Python type, or the error's status and message."""
    try:
        rows = db.execute(sql, params)
    except Exception as error:   # noqa: BLE001 - errors are compared
        return "error", (getattr(error, "status", None), str(error))
    return "ok", [tuple((type(v).__name__, v) for v in row) for row in rows]


def integer_programs(dsadb, rng):
    ours = dsadb.connect()
    lite = sqlite3.connect(":memory:")
    for db in (ours, lite):
        db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c INTEGER)")
    big = [(i, rng.choice(EXTREMES), rng.choice(EXTREMES), rng.choice(EXTREMES)) for i in range(40)]
    small = [(100 + i, rng.choice([None, rng.randrange(-9, 10)]), rng.choice([None, rng.randrange(-9, 10)]),
              rng.choice([None, rng.randrange(-9, 10)])) for i in range(40)]
    ours.executemany("INSERT INTO t VALUES (?, ?, ?, ?)", big + small)
    lite.executemany("INSERT INTO t VALUES (?, ?, ?, ?)", small)
    compared = errors = with_sqlite = 0
    for i in range(EXPRESSIONS):
        use_small = rng.random() < 0.35
        params = []
        if rng.random() < 0.5:
            fast, slow = integer_expression(rng, rng.randrange(1, 5), use_small, params)
            shapes = ("SELECT id, %s FROM t%s ORDER BY id", )
        else:
            fast, slow = boolean_expression(rng, rng.randrange(1, 4), use_small, params)
            shapes = ("SELECT id, %s FROM t%s ORDER BY id", "SELECT id FROM t WHERE %s%s ORDER BY id")
        where = " WHERE id >= 100" if use_small else ""
        for shape in shapes:
            if shape.startswith("SELECT id FROM t WHERE"):
                sql_fast = shape % (fast, " AND id >= 100" if use_small else "")
                sql_slow = shape % (slow, " AND id >= 100" if use_small else "")
            else:
                sql_fast = shape % (fast, where)
                sql_slow = shape % (slow, where)
            got = outcome(ours, sql_fast, params)
            want = outcome(ours, sql_slow, params)
            if got != want:
                raise AssertionError("INTEGER program differs:\n  %s %r\n  %s\n  %s" % (sql_fast, params,
                                                                                    str(got)[:300], str(want)[:300]))
            compared += 1
            if got[0] == "error":
                errors += 1
            elif use_small:
                # SQLite agrees where no 32-bit overflow or division by zero occurs.
                lite_rows = lite.execute(sql_fast.replace(" AND id >= 100", "").replace(" WHERE id >= 100", ""),
                                         params).fetchall()
                ours_rows = [tuple(int(v) if isinstance(v, bool) else v for _, v in row) for row in got[1]]
                if ours_rows != [tuple(r) for r in lite_rows]:
                    raise AssertionError("SQLite differs: %s %r\n  %s\n  %s" % (sql_fast, params, ours_rows[:6],
                                                                              lite_rows[:6]))
                with_sqlite += 1
    return compared, errors, with_sqlite


def join_tables(dsadb, rng):
    ours = dsadb.connect()
    lite = sqlite3.connect(":memory:")
    ddl = [
        "CREATE TABLE p (id INTEGER PRIMARY KEY, x INTEGER, y BIGINT, z INTEGER)",
        "CREATE TABLE q (k INTEGER PRIMARY KEY, w INTEGER, v BIGINT)",
        "CREATE TABLE r (n INTEGER PRIMARY KEY, u INTEGER)",
        "CREATE TABLE e (k INTEGER PRIMARY KEY, w INTEGER)",
    ]
    for db in (ours, lite):
        for sql in ddl:
            db.execute(sql)
    rows = {
        "p": [(i, rng.choice([None] + list(range(-6, 25))), rng.choice([None, rng.randrange(-5, 40)]),
               rng.choice([None, 0, 1, 2])) for i in range(60)],
        "q": [(k, rng.choice([None] + list(range(-10, 50))), rng.choice([None, rng.randrange(-5, 80)]))
              for k in rng.sample(range(-20, 60), 45)],
        "r": [(n, rng.choice([None] + list(range(-30, 120)))) for n in range(50)],
    }
    for table, data in rows.items():
        marks = ", ".join("?" * len(data[0]))
        for db in (ours, lite):
            db.executemany("INSERT INTO %s VALUES (%s)" % (table, marks), data)
    return ours, lite


def join_query(rng):
    lhs = rng.choice(["p.x * 2", "p.x + 3", "p.x - 1", "p.x * p.x", "(p.x + p.z) * 3", "ABS(p.x - 7)",
                      "MOD(p.x, 5)", "p.x / 2", "CAST(p.y AS INTEGER)", "COALESCE(p.x, p.z) + 1"])
    rhs_column = rng.choice(["q.w", "q.k", "q.w", "q.k"])
    on = "%s = %s" % ((rhs_column, lhs) if rng.random() < 0.6 else (lhs, rhs_column))
    if rng.random() < 0.3:
        on += " AND q.v %s p.y" % rng.choice(["=", ">", "<>"])
    if rng.random() < 0.2:
        on = "q.v = p.y * 2" + (" AND " + on if rng.random() < 0.5 else "")
    shape = rng.randrange(8)
    if shape == 0:
        return "SELECT p.id, q.k FROM p JOIN q ON %s ORDER BY 1, 2" % on
    if shape == 1:
        return "SELECT p.id, q.k, q.w FROM p LEFT JOIN q ON %s ORDER BY 1, 2" % on
    if shape == 2:
        return "SELECT p.id FROM p WHERE EXISTS (SELECT 1 FROM q WHERE %s) ORDER BY 1" % on
    if shape == 3:
        return "SELECT p.id FROM p WHERE NOT EXISTS (SELECT 1 FROM q WHERE %s) ORDER BY 1" % on
    if shape == 4:
        return ("SELECT p.id, q.k, r.n FROM p JOIN q ON %s JOIN r ON r.u = q.k * 2 + p.z ORDER BY 1, 2, 3" % on)
    if shape == 5:
        return "SELECT COUNT(*), SUM(q.k) FROM p JOIN q ON %s WHERE p.id %% 3 <> 1" % on
    if shape == 6:
        return "SELECT p.id, q.k FROM p RIGHT JOIN q ON %s ORDER BY 2, 1" % on
    return "SELECT p.id, q.k FROM p FULL JOIN q ON %s ORDER BY 1, 2" % on


def computed_joins(dsadb, rng):
    ours, lite = join_tables(dsadb, rng)
    compared = hashed = 0
    for i in range(JOINS):
        sql = join_query(rng)
        got = ours.execute(sql)
        want = lite.execute(sql).fetchall()
        got = [tuple(int(v) if hasattr(v, "as_integer_ratio") and not isinstance(v, float) else v for v in row)
               for row in got]
        if got != [tuple(r) for r in want]:
            raise AssertionError("join differs: %s\n  dsadb  %s\n  sqlite %s" % (sql, got[:8], want[:8]))
        plan = ours.execute("EXPLAIN " + sql)[0][0]
        if "NESTED LOOP" not in plan:
            hashed += 1
        compared += 1
    # Plans: an expression of earlier columns against a right column probes.
    plans = {
        "SELECT p.id FROM p JOIN q ON q.w = p.x * 2": "SCAN TABLE | INNER HASH JOIN",
        "SELECT p.id FROM p JOIN q ON q.k = p.x + 1": "SCAN TABLE | INNER JOIN USING INTEGER PRIMARY KEY",
        "SELECT p.id FROM p LEFT JOIN q ON p.x - 1 = q.w AND q.v = p.y":
            "SCAN TABLE | LEFT HASH JOIN (COMPOSITE KEY)",
        "SELECT p.id FROM p JOIN q ON q.w = q.k + p.x": "SCAN TABLE | INNER JOIN NESTED LOOP",
        "SELECT p.id FROM p JOIN q ON q.w = p.y + 1": "SCAN TABLE | INNER JOIN NESTED LOOP",
    }
    for sql, plan in plans.items():
        got = ours.execute("EXPLAIN " + sql)[0][0]
        if got != plan:
            raise AssertionError("EXPLAIN %s: %s, expected %s" % (sql, got, plan))
    # An empty right input computes nothing, so its errors never arise.
    if ours.execute("SELECT COUNT(*) FROM p LEFT JOIN e ON e.w = p.x / 0")[0][0] != 60:
        raise AssertionError("empty right input")
    try:
        ours.execute("SELECT COUNT(*) FROM p JOIN q ON q.w = p.x / 0")
        raise AssertionError("division by zero not raised")
    except dsadb.Error as error:
        if error.sqlstate != "22012":
            raise
    return compared, hashed, len(plans)


def main():
    dsadb = load_module(sys.argv[1])
    rng = random.Random(890)
    compared, errors, with_sqlite = integer_programs(dsadb, rng)
    joins, hashed, plans = computed_joins(dsadb, rng)
    print("evaluation: %d INTEGER programs (%d errors, %d with SQLite); %d computed-key joins (%d probed), "
          "%d plans" % (compared, errors, with_sqlite, joins, hashed, plans))


if __name__ == "__main__":
    main()
