"""PIVOT and UNPIVOT: random tables and clauses compared with SQLite, which
runs the same queries spelled as GROUP BY with CASE aggregates and as
UNION ALL; then the clause's rules and errors."""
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

AGGREGATES = ["SUM", "COUNT", "MIN", "MAX"]
KEYS = ["k1", "k2", "k3", "k4"]


def norm(rows):
    out = []
    for row in rows:
        out.append(tuple(round(v, 6) if isinstance(v, float) else v for v in row))
    return sorted(out, key=lambda r: tuple((v is None, str(type(v)), v if v is not None else 0) for v in r))


def expect_error(db, sql, state, args=()):
    try:
        db.execute(sql, args)
    except dsadb.Error as error:
        assert error.sqlstate == state, (sql, error.sqlstate, str(error))
        return
    raise AssertionError("no error: " + sql)


def run(seed):
    rng = random.Random(seed)
    db = dsadb.connect()
    lite = sqlite3.connect(":memory:")
    width = rng.randint(2, 4)
    groups = ["g%d" % i for i in range(rng.randint(0, 2))]
    values = ["v%d" % i for i in range(width)]
    columns = groups + ["key"] + values
    ddl = "CREATE TABLE src (id INTEGER PRIMARY KEY, %s)" % ", ".join(
        ["%s VARCHAR(4)" % g for g in groups] + ["key VARCHAR(4)"] + ["%s INTEGER" % v for v in values])
    db.execute(ddl)
    lite.execute(ddl)
    rows = []
    for i in range(rng.randint(0, 40)):
        row = [i]
        row += [rng.choice(["a", "b", None]) for _ in groups]
        row.append(rng.choice(KEYS + [None]))
        row += [rng.choice([None, rng.randint(-50, 50)]) for _ in values]
        rows.append(tuple(row))
    insert = "INSERT INTO src VALUES (%s)" % ", ".join("?" * (len(columns) + 1))
    for row in rows:
        db.execute(insert, row)
        lite.execute(insert, row)
    checks = 0
    for _ in range(25):
        # PIVOT over the table without its key column: every other column groups.
        aggregates = rng.sample(AGGREGATES, rng.randint(1, 2))
        measure = rng.choice(values)
        keys = rng.sample(KEYS, rng.randint(1, 3))
        kept = [c for c in groups + values if c != measure and rng.random() < 0.5]
        inner = "SELECT %s FROM src" % ", ".join(kept + ["key", measure])
        named = len(aggregates) > 1
        calls = ", ".join("%s(%s)%s" % (a, measure, " AS %s" % a.lower() if named else "") for a in aggregates)
        sql = "SELECT * FROM (%s) PIVOT (%s FOR key IN (%s))" % (
            inner, calls, ", ".join("'%s'" % k for k in keys))
        got = db.execute(sql)
        cases = []
        for k in keys:
            for a in aggregates:
                arg = "CASE WHEN key = '%s' THEN %s END" % (k, measure)
                cases.append("%s(%s)" % (a, arg))
        lite_sql = "SELECT %s FROM (%s)%s" % (", ".join(kept + cases), inner,
                                              " GROUP BY " + ", ".join(kept) if kept else "")
        want = lite.execute(lite_sql).fetchall()
        assert norm(got) == norm(want), (sql, got, want)
        checks += 1
        # The output names: the value, with the aggregate's name when several.
        if rng.random() < 0.2:
            db.execute("CREATE TABLE named AS (%s) WITH NO DATA" % sql)
            names = [r[0] for r in db.execute(
                "SELECT column_name FROM information_schema.columns WHERE table_name = 'named' "
                "ORDER BY ordinal_position")]
            db.execute("DROP TABLE named")
            expect = kept + ["%s_%s" % (k, a.lower()) if named else k for k in keys for a in aggregates]
            assert names == expect, (names, expect)
            checks += 1
        # UNPIVOT the value columns, with or without the null rows.
        chosen = rng.sample(values, rng.randint(1, len(values)))
        include = rng.random() < 0.4
        sql = "SELECT * FROM src UNPIVOT %s NULLS (val FOR col IN (%s))" % (
            "INCLUDE" if include else "EXCLUDE", ", ".join(chosen))
        got = db.execute(sql)
        rest = [c for c in ["id"] + columns if c not in chosen]
        arms = []
        for c in chosen:
            arm = "SELECT %s, '%s', %s FROM src" % (", ".join(rest), c, c)
            if not include:
                arm += " WHERE %s IS NOT NULL" % c
            arms.append(arm)
        want = lite.execute(" UNION ALL ".join(arms)).fetchall()
        assert norm(got) == norm(want), (sql, got, want)
        checks += 1
        # UNPIVOT, then PIVOT back: the non-null values return.
        if not include and len(chosen) > 1:
            sql = ("SELECT * FROM (SELECT id, col, val FROM src UNPIVOT (val FOR col IN (%s))) "
                   "PIVOT (MAX(val) FOR col IN (%s))" % (", ".join(chosen), ", ".join(chosen)))
            got = db.execute(sql)
            want = lite.execute("SELECT id, %s FROM src WHERE %s" % (
                ", ".join(chosen), " OR ".join("%s IS NOT NULL" % c for c in chosen))).fetchall()
            assert norm(got) == norm(want), (sql, got, want)
            checks += 1
    return checks


def rules():
    db = dsadb.connect()
    db.execute("CREATE TABLE sales (region VARCHAR(10), quarter VARCHAR(2), amount INTEGER, units INTEGER)")
    db.execute("INSERT INTO sales VALUES ('north', 'Q1', 10, 1), ('north', 'Q2', 20, 2), "
               "('south', 'Q1', 30, 3), ('south', 'Q1', 5, 1), ('east', 'Q3', 7, 7)")
    db.execute("CREATE TABLE wide (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c DECIMAL(6, 2))")
    db.execute("INSERT INTO wide VALUES (1, 10, NULL, 30.5), (2, NULL, NULL, NULL), (3, 1, 2, 3)")
    n = 0

    def same(sql, want, args=()):
        nonlocal n
        got = db.execute(sql, args)
        assert got == want, (sql, got, want)
        n += 1

    # Columns the clause does not name group the rows.
    same("SELECT * FROM sales PIVOT (SUM(amount) FOR quarter IN ('Q1', 'Q2')) ORDER BY region, units",
         [("east", 7, None, None), ("north", 1, 10, None), ("north", 2, None, 20),
          ("south", 1, 5, None), ("south", 3, 30, None)])
    # Several aggregates: value_aggregate names; COUNT(*) counts the value's rows.
    same("SELECT region, q1_n, q1_total FROM (SELECT region, quarter, amount FROM sales) "
         "PIVOT (SUM(amount) AS total, COUNT(*) AS n FOR quarter IN ('Q1' AS q1)) ORDER BY region",
         [("east", 0, None), ("north", 1, 10), ("south", 2, 35)])
    # FILTER narrows an aggregate further; the columns it reads group no
    # rows. A qualified column reads the FROM item.
    same("SELECT * FROM (SELECT quarter, amount, units FROM sales) s "
         "PIVOT (SUM(s.amount) FILTER (WHERE units > 1) FOR quarter IN ('Q1', 'Q2'))", [(30, 20)])
    same("SELECT * FROM (SELECT region, quarter, amount FROM sales) s "
         "PIVOT (SUM(s.amount) FOR quarter IN ('Q1')) ORDER BY s.region", [("east", None), ("north", 10), ("south", 35)])
    # SQL Server's bare and bracketed names, and a row of FOR columns.
    same("SELECT * FROM (SELECT quarter, amount FROM sales) PIVOT (SUM(amount) FOR quarter IN (Q1, [Q3]))",
         [(45, 7)])
    same("SELECT * FROM (SELECT region, quarter, amount FROM sales) "
         "PIVOT (SUM(amount) FOR (region, quarter) IN (('north', 'Q1') AS nq1, ('south', 'Q1')))",
         [(10, 35)])
    # Parameters in the input, then outside: bound in order.
    same("SELECT * FROM (SELECT id, a FROM wide WHERE id > ?) PIVOT (SUM(a) FOR id IN (2 AS two, 3 AS three)) "
         "WHERE three = ?", [(None, 1)], (1, 1))
    # UNPIVOT: nulls left out by default, the literal names the item.
    same("SELECT * FROM wide UNPIVOT (v FOR k IN (a AS 'first', c)) ORDER BY id, k",
         [(1, None, "c", 30.5), (1, None, "first", 10), (3, 2, "c", 3), (3, 2, "first", 1)])
    same("SELECT COUNT(*) FROM wide UNPIVOT INCLUDE NULLS (v FOR k IN (a, b, c))", [(9,)])
    same("SELECT * FROM wide UNPIVOT ((x, y) FOR k IN ((a, b) AS 'ab', (c, id))) ORDER BY k, y",
         [("ab", 10, None), ("ab", 1, 2), ("c_id", 30.5, 1), ("c_id", None, 2), ("c_id", 3, 3)])
    # The result joins and nests like any derived table.
    same("SELECT u.k, s.region FROM wide UNPIVOT (v FOR k IN (a, c)) AS u JOIN sales s ON s.amount = u.v "
         "ORDER BY 1", [("a", "north")])
    same("WITH x AS (SELECT id, a, b FROM wide) SELECT * FROM x UNPIVOT (v FOR k IN (a, b)) ORDER BY id, k",
         [(1, "a", 10), (3, "a", 1), (3, "b", 2)])
    same("SELECT (SELECT COUNT(*) FROM wide UNPIVOT (v FOR k IN (a, b))) FROM sales WHERE region = 'east'",
         [(3,)])
    # LATERAL VALUES of bare outer columns: typed once the outer row is.
    same("SELECT w.id, u.n, u.v FROM wide w CROSS JOIN LATERAL (VALUES ('a', w.a), ('b', w.b)) AS u(n, v) "
         "WHERE u.v IS NOT NULL ORDER BY 1, 2", [(1, "a", 10), (3, "a", 1), (3, "b", 2)])
    # PIVOT and UNPIVOT stay usable as names.
    same("SELECT pivot FROM (SELECT 1 AS pivot) pivot", [(1,)])
    same("SELECT unpivot.region FROM sales unpivot WHERE unpivot.units = 7", [("east",)])
    # Errors.
    expect_error(db, "SELECT * FROM sales PIVOT (SUM(amount) FOR nope IN ('Q1'))", "42703")
    expect_error(db, "SELECT * FROM sales PIVOT (SUM(nope) FOR quarter IN ('Q1'))", "42703")
    expect_error(db, "SELECT * FROM sales PIVOT (amount FOR quarter IN ('Q1'))", "42601")
    expect_error(db, "SELECT * FROM sales PIVOT (SUM(amount) FOR quarter IN (?))", "42601", ("Q1",))
    expect_error(db, "SELECT * FROM sales PIVOT (SUM(amount) FOR quarter IN ('Q1', 'Q1'))", "42710")
    expect_error(db, "SELECT * FROM wide UNPIVOT (v FOR k IN (a, zz))", "42703")
    expect_error(db, "SELECT * FROM wide UNPIVOT (v FOR k IN (a, a))", "42000")
    expect_error(db, "SELECT * FROM wide UNPIVOT ((x, y) FOR k IN (a, b))", "42601")
    expect_error(db, "SELECT * FROM sales UNPIVOT (v FOR k IN (region, amount))", "42804")
    n += 9
    return n


total = sum(run(seed) for seed in range(40))
print("pivot: %d queries compared with SQLite, %d rule checks" % (total, rules()))
