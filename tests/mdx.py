#!/usr/bin/env python3
"""MDX over cubes (cube.c, mdx.c, mdx_eval.c).

Checks:
  - CREATE CUBE and DROP CUBE: their errors (names, columns the session
    cannot read, measures that are not aggregates), IF NOT EXISTS, OR
    REPLACE, ownership, dumps that make the cube again, a directory
    reopened with its cubes;
  - MDX's functions on a small star schema whose answers were worked by
    hand: navigation, set algebra, ordering, top-n, filters, aggregates,
    calculated members and their solve order, named sets, slicers, NON
    EMPTY, ranges, periods, strings, the regressions, the drills,
    Exists, Leaves, Root and LinkMember;
  - SET language = mdx, MDX read in SQL's sessions, prepared statements
    that prepare again when a cube changes;
  - cubes' CALCULATED MEASUREs (every query's, hidden by a query's own
    member of the name, dumped and restored) and DRILLTHROUGH (the fact
    rows under one cell, RETURN's columns, MAXROWS);
  - PostgreSQL's protocol (with psycopg when it is installed): simple
    and extended queries, the columns' names and types, a statement
    described before it runs, errors and their positions, DRILLTHROUGH's
    columns;
  - random star schemas (dangling and NULL keys, NULL measures, captions
    and orderings, a degenerate dimension), random queries (the drills
    and Exists, and regressions over another hierarchy's level among
    them) and random drillthroughs, answered by a model in Python that
    reads the rows itself; half the cubes have aggregates (incremental views the cells
    are read from when one holds them), and new facts come between
    queries;
  - aggregates: which cells read them (EXPLAIN), DROP and OR REPLACE,
    dumps, a session that may not read one, incremental_maintenance =
    commit;
  - cells read from the facts grouped by their dimensions' keys
    (mdx_key_grouping): the answers of the joins, by key types too
    (INTEGER, SMALLINT and BIGINT keys by value; DECIMAL and DOUBLE keys
    read by the join), with filters, aggregate
    members, subselects, dangling and NULL keys, and the dimensions it
    leaves to the joins (keys of text, or repeated); degenerate
    dimensions, whose levels are expressions over the facts' columns,
    grouped by those values beside the keys.

Usage: mdx.py DSADB_MODULE.so DSADB_CLI [SEED] [QUERIES]
"""
import decimal
import importlib.util
import os
import random
import shutil
import sys
import tempfile

CHECKS = [0]
D = decimal.Decimal


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def raises(fn, fragment):
    fragments = fragment if isinstance(fragment, tuple) else (fragment,)
    try:
        fn()
    except Exception as e:
        check(any(f.lower() in str(e).lower() for f in fragments), ("the error", fragment, str(e)))
        return e
    check(False, ("expected an error", fragment))


def near(a, b):
    if a is None or b is None:
        return a is None and b is None
    if isinstance(a, str) or isinstance(b, str):
        return str(a) == str(b)
    if isinstance(a, bool) or isinstance(b, bool):
        return a == b
    x, y = float(a), float(b)
    return abs(x - y) <= 1e-6 * max(1.0, abs(y))


def same_rows(got, want, context):
    check(len(got) == len(want), (context, "rows", len(got), len(want), got[:5], want[:5]))
    for i, (g, w) in enumerate(zip(got, want)):
        check(len(g) == len(w), (context, "width", i, g, w))
        for j, (a, b) in enumerate(zip(g, w)):
            check(near(a, b), (context, "row", i, "column", j, g, w))


SCHEMA = """
CREATE TABLE dates (id int PRIMARY KEY, y int, q text, m int, mname text);
INSERT INTO dates VALUES (1, 2023, 'Q1', 1, 'Jan'), (2, 2023, 'Q1', 2, 'Feb'), (3, 2023, 'Q2', 4, 'Apr'),
  (4, 2024, 'Q1', 1, 'Jan'), (5, 2024, 'Q2', 5, 'May');
CREATE TABLE products (id int PRIMARY KEY, cat text, sub text, name text, brand text);
INSERT INTO products VALUES (1,'Bikes','Road','R100','Acme'),(2,'Bikes','Mountain','M200','Bolt'),
  (3,'Gear','Helmets','H1','Acme'),(4,'Gear','Gloves','G1','Bolt');
CREATE TABLE sales (date_id int, product_id int, channel text, amount decimal(10,2), qty int);
INSERT INTO sales VALUES (1,1,'web',100.00,1),(1,2,'store',250.50,2),(2,3,'web',30.00,3),(3,1,'store',120.00,1),
  (4,4,'web',15.25,5),(5,2,'web',300.00,1),(5,3,'store',45.00,2);
CREATE CUBE sales_cube ON sales (
  DIMENSION time FROM dates KEY date_id REFERENCES id
    LEVELS (y AS year, q AS quarter, m AS month CAPTION mname ORDER BY m),
  DIMENSION product FROM products KEY product_id REFERENCES id
    HIERARCHY category LEVELS (cat AS category, sub AS subcategory, name)
    HIERARCHY brand LEVELS (brand),
  DIMENSION channel LEVELS (channel),
  MEASURE revenue AS SUM(amount), MEASURE units AS SUM(qty), MEASURE orders AS COUNT(*),
  MEASURE avg_price AS AVG(amount), MEASURE channels AS COUNT(DISTINCT channel))
"""


def run_script(db, text):
    for statement in text.split(";\n"):
        if statement.strip():
            db.execute(statement)


def fixed(dsadb):
    db = dsadb.connect()
    run_script(db, SCHEMA)
    q = db.execute

    def rows(text, want):
        same_rows(q(text), want, text)

    # Levels, hierarchies, crossjoins and the measures' own aggregates.
    rows("SELECT {[Measures].[revenue], [Measures].[units]} ON COLUMNS, [time].[year].Members ON ROWS FROM [sales_cube]",
         [(2023, D("500.50"), 7), (2024, D("360.25"), 8)])
    rows("SELECT [Measures].Members ON 0, NON EMPTY [time].[month].Members ON 1 FROM sales_cube",
         [(2023, "Q1", "Jan", D("350.50"), 3, 2, D("175.25"), 2), (2023, "Q1", "Feb", D("30.00"), 3, 1, D("30"), 1),
          (2023, "Q2", "Apr", D("120.00"), 1, 1, D("120"), 1), (2024, "Q1", "Jan", D("15.25"), 5, 1, D("15.25"), 1),
          (2024, "Q2", "May", D("345.00"), 3, 2, D("172.5"), 2)])
    rows("SELECT [channel].Members ON 0, [product].[category].[category].Members * [time].[year].Members ON 1 "
         "FROM sales_cube WHERE [Measures].[revenue]",
         [("Bikes", 2023, D("470.50"), D("370.50"), D("100.00")), ("Bikes", 2024, D("300.00"), None, D("300.00")),
          ("Gear", 2023, D("30.00"), None, D("30.00")), ("Gear", 2024, D("60.25"), D("45.00"), D("15.25"))])
    rows("SELECT [time].Members ON 1, [Measures].[orders] ON 0 FROM sales_cube",
         [(None, None, None, 7), (2023, None, None, 4), (2023, "Q1", None, 3), (2023, "Q1", "Jan", 2),
          (2023, "Q1", "Feb", 1), (2023, "Q2", None, 1), (2023, "Q2", "Apr", 1), (2024, None, None, 3),
          (2024, "Q1", None, 1), (2024, "Q1", "Jan", 1), (2024, "Q2", None, 2), (2024, "Q2", "May", 2)])
    # No axes: one cell; axis 0 only: one row.
    rows("SELECT FROM [sales_cube]", [(D("860.75"),)])
    rows("SELECT FROM [sales_cube] WHERE ([time].[2024], [Measures].[units])", [(8,)])
    rows("SELECT [time].[2024].Children ON 0 FROM sales_cube", [(D("15.25"), D("345.00"))])
    # Slicers: a member, a tuple, a set (one slice, each fact row once).
    rows("SELECT [Measures].[revenue] ON 0 FROM sales_cube WHERE [channel].[web]", [(D("445.25"),)])
    rows("SELECT [Measures].[orders] ON 0 FROM sales_cube WHERE {[channel].[web], [channel].[store]}", [(7,)])
    rows("SELECT [Measures].[avg_price] ON 0 FROM sales_cube WHERE {[time].[2023].[Q1], [time].[2023]}",
         [(D("125.125"),)])
    rows("SELECT [Measures].[channels] ON 0, [time].[year].Members ON 1 FROM sales_cube WHERE {[product].[R100], "
         "[product].[H1]}", [(2023, 2), (2024, 1)])
    # Calculated members: ratios, solve order, Aggregate of non-additive measures.
    rows("WITH MEMBER [Measures].[price] AS [Measures].[revenue] / [Measures].[units] "
         "SELECT {[Measures].[revenue], [Measures].[units], [Measures].[price]} ON 0, "
         "[product].[brand].[brand].Members ON 1 FROM sales_cube",
         [("Acme", D("295.00"), 7, 295 / 7.0), ("Bolt", D("565.75"), 8, 565.75 / 8)])
    rows("WITH MEMBER [time].[both] AS Aggregate({[time].[2023], [time].[2024]}) "
         "SELECT {[Measures].[revenue], [Measures].[avg_price], [Measures].[orders], [Measures].[channels]} ON 0, "
         "{[time].[2023], [time].[2024], [time].[both]} ON 1 FROM sales_cube",
         [("2023", D("500.50"), D("125.125"), 4, 2), ("2024", D("360.25"), D("120.083333"), 3, 2),
          ("both", D("860.75"), D("122.964286"), 7, 2)])
    rows("WITH MEMBER [time].[diff] AS [time].[2024] - [time].[2023] "
         "MEMBER [Measures].[price] AS [Measures].[revenue] / [Measures].[units], SOLVE_ORDER = 5 "
         "SELECT {[Measures].[units], [Measures].[price]} ON 0, {[time].[2023], [time].[2024], [time].[diff]} ON 1 "
         "FROM sales_cube",
         [("2023", 7, 500.5 / 7), ("2024", 8, 360.25 / 8), ("diff", 1, (360.25 - 500.5) / 1)])
    rows("WITH MEMBER [time].[diff] AS [time].[2024] - [time].[2023], SOLVE_ORDER = 9 "
         "MEMBER [Measures].[price] AS [Measures].[revenue] / [Measures].[units], SOLVE_ORDER = 5 "
         "SELECT {[Measures].[price]} ON 0, {[time].[diff]} ON 1 FROM sales_cube",
         [("diff", 360.25 / 8 - 500.5 / 7)])
    rows("WITH MEMBER [Measures].[growth] AS [Measures].[revenue] - ([Measures].[revenue], "
         "[time].CurrentMember.PrevMember) SELECT {[Measures].[revenue], [Measures].[growth]} ON 0, "
         "[time].[year].Members ON 1 FROM sales_cube",
         [(2023, D("500.50"), D("500.50")), (2024, D("360.25"), D("-140.25"))])
    rows("WITH MEMBER [Measures].[share] AS [Measures].[revenue] / ([Measures].[revenue], [product].[category].[All]) "
         "SELECT [Measures].[share] ON 0, [product].[category].[category].Members ON 1 FROM sales_cube",
         [("Bikes", 770.5 / 860.75), ("Gear", 90.25 / 860.75)])
    rows("WITH MEMBER [Measures].[ytd] AS Sum(Ytd([time].CurrentMember), [Measures].[revenue]) "
         "SELECT [Measures].[ytd] ON 0, [time].[month].Members ON 1 FROM sales_cube",
         [(2023, "Q1", "Jan", D("350.50")), (2023, "Q1", "Feb", D("380.50")), (2023, "Q2", "Apr", D("500.50")),
          (2024, "Q1", "Jan", D("15.25")), (2024, "Q2", "May", D("360.25"))])
    # Level types: Ytd, Qtd and Mtd find their levels by TYPE; with no
    # argument, the current member of the first hierarchy that has one.
    q("CREATE CUBE typed ON sales (DIMENSION time FROM dates KEY date_id REFERENCES id LEVELS "
      "(y AS year TYPE YEARS, q AS quarter TYPE QUARTERS, m AS month CAPTION mname ORDER BY m TYPE MONTHS), "
      "DIMENSION channel LEVELS (channel), MEASURE revenue AS SUM(amount))")
    rows("WITH MEMBER [Measures].[ytd] AS Sum(Ytd(), [Measures].[revenue]) "
         "MEMBER [Measures].[qtd] AS Sum(Qtd(), [Measures].[revenue]) "
         "MEMBER [Measures].[mtd] AS Sum(Mtd(), [Measures].[revenue]) "
         "SELECT {[Measures].[ytd], [Measures].[qtd], [Measures].[mtd]} ON 0, [time].[month].Members ON 1 FROM typed",
         [(2023, "Q1", "Jan", D("350.50"), D("350.50"), D("350.50")),
          (2023, "Q1", "Feb", D("380.50"), D("380.50"), D("30.00")),
          (2023, "Q2", "Apr", D("500.50"), D("120.00"), D("120.00")),
          (2024, "Q1", "Jan", D("15.25"), D("15.25"), D("15.25")),
          (2024, "Q2", "May", D("360.25"), D("345.00"), D("345.00"))])
    rows("WITH MEMBER [Measures].[q] AS Sum(Qtd([time].[2023]), [Measures].[revenue]) SELECT [Measures].[q] ON 0 "
         "FROM typed", [(None,)])
    raises(lambda: q("WITH MEMBER [Measures].[w] AS Sum(Wtd(), [Measures].[revenue]) SELECT [Measures].[w] ON 0 "
                     "FROM typed"), "TYPE WEEKS")
    raises(lambda: q("WITH MEMBER [Measures].[w] AS Sum(Qtd([channel].[web]), [Measures].[revenue]) "
                     "SELECT [Measures].[w] ON 0 FROM typed"), "TYPE QUARTERS")
    check("q AS \"quarter\" TYPE QUARTERS" in q("SELECT definition FROM dsadb_cubes WHERE cube_name = 'typed'")[0][0],
          "TYPE kept in the definition")
    raises(lambda: q("CREATE CUBE bad ON sales (DIMENSION time FROM dates KEY date_id REFERENCES id LEVELS "
                     "(y AS year TYPE MONTHS, m AS month TYPE YEARS), MEASURE r AS SUM(amount))"), "YEARS down to")
    q("DROP CUBE typed")
    # Session members and sets: every query of their cube has them, a
    # query's own WITH of the same name hides them, DROP ends them.
    q("CREATE SESSION MEMBER [sales_cube].[Measures].[price] AS '[Measures].[revenue] / [Measures].[units]', "
      "SOLVE_ORDER = 5")
    q("CREATE SET [sales_cube].[top2] AS TopCount([product].[category].[name].Members, 2, [Measures].[revenue])")
    q("CREATE MEMBER [sales_cube].[time].[both] AS Aggregate({[time].[2023], [time].[2024]})")
    rows("SELECT {[Measures].[revenue], [Measures].[price]} ON 0, [channel].[channel].[channel].Members ON 1 "
         "FROM sales_cube", [("store", D("415.50"), 415.5 / 5), ("web", D("445.25"), 445.25 / 10)])
    rows("SELECT [Measures].[revenue] ON 0, [top2] ON 1 FROM sales_cube",
         [("Bikes", "Mountain", "M200", D("550.50")), ("Bikes", "Road", "R100", D("220.00"))])
    rows("SELECT [Measures].[orders] ON 0, {[time].[2023], [time].[both]} ON 1 FROM sales_cube",
         [("2023", 4), ("both", 7)])
    rows("WITH MEMBER [Measures].[price] AS 1 SELECT [Measures].[price] ON 0 FROM sales_cube", [(1,)])
    raises(lambda: q("CREATE MEMBER [sales_cube].[Measures].[price] AS 2"), "drop it first")
    raises(lambda: q("CREATE MEMBER [sales_cube].[Measures].[revenue] AS 2"), "already has a measure")
    raises(lambda: q("CREATE MEMBER [sales_cube].[nodim].[x] AS 2"), "no dimension nodim")
    raises(lambda: q("CREATE MEMBER [nocube].[Measures].[x] AS 2"), "unknown cube")
    raises(lambda: q("CREATE MEMBER CURRENTCUBE.[Measures].[x] AS 2"), "expected [cube]")
    raises(lambda: q("CREATE MEMBER [sales_cube].[Measures].[x] AS ([Measures].[revenue]"), "expected")
    other = dsadb.connect()
    run_script(other, SCHEMA)
    raises(lambda: other.execute("SELECT [Measures].[price] ON 0 FROM sales_cube"), "unknown")
    other.close()
    q("DROP MEMBER [sales_cube].[Measures].[price]")
    q("DROP SET [sales_cube].[top2]")
    q("DROP SESSION MEMBER [sales_cube].[time].[both]")
    raises(lambda: q("SELECT [Measures].[price] ON 0 FROM sales_cube"), "unknown")
    raises(lambda: q("DROP MEMBER [sales_cube].[Measures].[price]"), "has no member")
    # Subselects: the space the query reads. Facts outside it are gone
    # from every cell (totals are of what it holds), and so are the
    # members of its dimensions outside it; its WHERE is its own context.
    rows("SELECT [Measures].[revenue] ON 0, [time].Members ON 1 FROM (SELECT {[time].[2023].[Q1]} ON 0 "
         "FROM sales_cube)",
         [(None, None, None, D("380.50")), (2023, None, None, D("380.50")), (2023, "Q1", None, D("380.50")),
          (2023, "Q1", "Jan", D("350.50")), (2023, "Q1", "Feb", D("30.00"))])
    rows("SELECT [Measures].[revenue] ON 0, [channel].Members ON 1 FROM (SELECT {[time].[2024]} ON 0 FROM sales_cube)",
         [(None, D("360.25")), ("store", D("45.00")), ("web", D("315.25"))])
    rows("SELECT FROM (SELECT {[time].[2024]} ON 0, {[channel].[web]} ON 1 FROM sales_cube)", [(D("315.25"),)])
    rows("SELECT [Measures].[revenue] ON 0, [product].[brand].[brand].Members ON 1 FROM "
         "(SELECT {[product].[category].[Bikes].[Road]} ON 0 FROM sales_cube)", [("Acme", D("220.00"))])
    rows("SELECT [Measures].[revenue] ON 0, [time].[year].Members ON 1 FROM (SELECT {[time].[2023]} ON 0 FROM "
         "(SELECT {[time].[2023].[Q2], [time].[2024]} ON 0 FROM sales_cube))", [(2023, D("120.00"))])
    rows("SELECT [Measures].[revenue] ON 0, [product].[category].[name].Members ON 1 FROM (SELECT NON EMPTY "
         "[product].[category].[name].Members ON 0 FROM sales_cube WHERE [channel].[store])",
         [("Bikes", "Mountain", "M200", D("550.50")), ("Bikes", "Road", "R100", D("220.00")),
          ("Gear", "Helmets", "H1", D("75.00"))])
    rows("SELECT [Measures].[revenue] ON 0 FROM (SELECT {[time].[All]} ON 0 FROM sales_cube)", [(D("860.75"),)])
    rows("DRILLTHROUGH SELECT FROM (SELECT {[channel].[web]} ON 0 FROM sales_cube) WHERE [time].[2023]",
         [(1, 1, "web", D("100.00"), 1), (2, 3, "web", D("30.00"), 3)])
    raises(lambda: q("WITH MEMBER [time].[x] AS 1 SELECT [Measures].[revenue] ON 0 FROM "
                     "(SELECT {[time].[x]} ON 0 FROM sales_cube)"), "cube's own members")
    raises(lambda: q("SELECT [Measures].[revenue] ON 0 FROM (SELECT {[time].[2024]} ON 0 FROM sales_cube"),
           "expected )")
    # Sets: top-n, ordering, filters, ranges, descendants, set algebra.
    rows("SELECT [Measures].[revenue] ON 0, TopCount([product].[category].[name].Members, 2, [Measures].[revenue]) "
         "ON 1 FROM sales_cube", [("Bikes", "Mountain", "M200", D("550.50")), ("Bikes", "Road", "R100", D("220.00"))])
    rows("SELECT [Measures].[revenue] ON 0, BottomCount([product].[category].[name].Members, 1, [Measures].[revenue])"
         " ON 1 FROM sales_cube", [("Gear", "Gloves", "G1", D("15.25"))])
    rows("SELECT [Measures].[revenue] ON 0, Order([product].[category].[subcategory].Members, [Measures].[revenue], "
         "DESC) ON 1 FROM sales_cube",
         [("Bikes", "Mountain", D("550.50")), ("Bikes", "Road", D("220.00")), ("Gear", "Helmets", D("75.00")),
          ("Gear", "Gloves", D("15.25"))])
    rows("SELECT [Measures].[revenue] ON 0, Order([product].[category].[subcategory].Members, [Measures].[revenue], "
         "BASC) ON 1 FROM sales_cube",
         [("Gear", "Gloves", D("15.25")), ("Gear", "Helmets", D("75.00")), ("Bikes", "Road", D("220.00")),
          ("Bikes", "Mountain", D("550.50"))])
    rows("SELECT [Measures].[revenue] ON 0, Filter([product].[category].[name].Members, [Measures].[revenue] > 100) "
         "ON 1 FROM sales_cube", [("Bikes", "Mountain", "M200", D("550.50")), ("Bikes", "Road", "R100", D("220.00"))])
    rows("SELECT [Measures].[revenue] ON 0, {[time].[2023].[Q1].&[1]:[time].[2024].[Q1].[Jan]} ON 1 FROM sales_cube",
         [(2023, "Q1", "Jan", D("350.50")), (2023, "Q1", "Feb", D("30.00")), (2023, "Q2", "Apr", D("120.00")),
          (2024, "Q1", "Jan", D("15.25"))])
    rows("SELECT [Measures].[revenue] ON 0, Descendants([time].[2023], [time].[month], SELF_AND_BEFORE) ON 1 "
         "FROM sales_cube",
         [(2023, None, None, D("500.50")), (2023, "Q1", None, D("380.50")), (2023, "Q1", "Jan", D("350.50")),
          (2023, "Q1", "Feb", D("30.00")), (2023, "Q2", None, D("120.00")), (2023, "Q2", "Apr", D("120.00"))])
    rows("SELECT [Measures].[orders] ON 0, Descendants([product].[category].[Gear], , LEAVES) ON 1 FROM sales_cube",
         [("Gear", "Gloves", "G1", 1), ("Gear", "Helmets", "H1", 2)])
    rows("SELECT [Measures].[orders] ON 0, Hierarchize({[time].[2024], [time].[2023].[Q2], [time].[2023]}) ON 1 "
         "FROM sales_cube", [(2023, None, 4), (2023, "Q2", 1), (2024, None, 3)])
    rows("SELECT [Measures].[orders] ON 0, Except([time].[year].Members, {[time].[2023]}) + {[time].[2023]} ON 1 "
         "FROM sales_cube", [(2024, 3), (2023, 4)])
    rows("SELECT [Measures].[orders] ON 0, Head(Tail([time].[month].Members, 3), 2) ON 1 FROM sales_cube",
         [(2023, "Q2", "Apr", 1), (2024, "Q1", "Jan", 1)])
    rows("SELECT [Measures].[orders] ON 0, Generate([time].[year].Members, Head([time].CurrentMember.Children, 1))"
         " ON 1 FROM sales_cube", [(2023, "Q1", 3), (2024, "Q1", 1)])
    rows("SELECT [Measures].[units] ON 0, NonEmpty([product].[category].[name].Members, {[channel].[store]}) ON 1 "
         "FROM sales_cube", [("Bikes", "Mountain", "M200", 3), ("Bikes", "Road", "R100", 2), ("Gear", "Helmets", "H1", 5)])
    rows("SELECT NON EMPTY [channel].[channel].[channel].Members ON 0, NON EMPTY [product].[category].[name].Members "
         "ON 1 FROM sales_cube WHERE ([time].[2024], [Measures].[units])",
         [("Bikes", "Mountain", "M200", None, 1), ("Gear", "Gloves", "G1", None, 5), ("Gear", "Helmets", "H1", 2, None)])
    rows("WITH SET [top] AS TopCount([product].[category].[name].Members, 3, [Measures].[units]) "
         "MEMBER [Measures].[rank] AS Rank([product].[category].CurrentMember, [top]) "
         "SELECT {[Measures].[units], [Measures].[rank]} ON 0, [top] ON 1 FROM sales_cube",
         [("Gear", "Gloves", "G1", 5, 1), ("Gear", "Helmets", "H1", 5, 2), ("Bikes", "Mountain", "M200", 3, 3)])
    rows("WITH MEMBER [Measures].[c] AS Count([time].[month].Members) MEMBER [Measures].[s] AS "
         "Sum([time].[month].Members, [Measures].[units]) MEMBER [Measures].[a] AS Avg([time].[month].Members, "
         "[Measures].[units]) MEMBER [Measures].[mx] AS Max([time].[month].Members, [Measures].[units]) "
         "SELECT {[Measures].[c], [Measures].[s], [Measures].[a], [Measures].[mx]} ON 0 FROM sales_cube",
         [(5, 15, 3.0, 5)])
    # Names, strings and the member functions.
    rows("WITH MEMBER [Measures].[n] AS [time].CurrentMember.Name MEMBER [Measures].[u] AS "
         "[time].CurrentMember.UniqueName MEMBER [Measures].[p] AS [time].CurrentMember.Parent.Name "
         "SELECT {[Measures].[n], [Measures].[u], [Measures].[p]} ON 0, [time].[quarter].Members ON 1 FROM sales_cube",
         [(2023, "Q1", "Q1", "[time].[2023].[Q1]", "2023"), (2023, "Q2", "Q2", "[time].[2023].[Q2]", "2023"),
          (2024, "Q1", "Q1", "[time].[2024].[Q1]", "2024"), (2024, "Q2", "Q2", "[time].[2024].[Q2]", "2024")])
    rows("WITH MEMBER [Measures].[k] AS [time].[2023].[Q1].[Feb].Properties(\"KEY\") "
         "MEMBER [Measures].[l] AS [time].[2023].[Q1].[Feb].Level.Name "
         "MEMBER [Measures].[s] AS SetToStr({[time].[2024], [time].[2024].[Q2]}) "
         "MEMBER [Measures].[c] AS CoalesceEmpty(([Measures].[units], [time].[2023].[Q1].[Jan].Lag(1)), 0) "
         "MEMBER [Measures].[t] AS UCase(Left([product].[category].[Bikes].FirstChild.Name, 3)) "
         "SELECT {[Measures].[k], [Measures].[l], [Measures].[s], [Measures].[c], [Measures].[t]} ON 0 FROM sales_cube",
         [(2, "month", "{[time].[2024], [time].[2024].[Q2]}", 0, "MOU")])
    rows("SELECT [Measures].[orders] ON 0, {ParallelPeriod([time].[year], 1, [time].[2024].[Q2].[May]), "
         "OpeningPeriod([time].[month], [time].[2024]), ClosingPeriod([time].[month], [time].[2023])} ON 1 "
         "FROM sales_cube", [(2023, "Q2", "Apr", 1), (2024, "Q1", "Jan", 1), (2023, "Q2", "Apr", 1)])
    rows("SELECT [Measures].[orders] ON 0, StrToSet('{[time].[2024].[Q2], [time].[2023]}') ON 1 FROM sales_cube",
         [(2024, "Q2", 2), (2023, None, 4)])
    rows("SELECT [Measures].[orders] ON 0, [product].[brand].[Acme] : [product].[brand].[Bolt] ON 1 FROM sales_cube",
         [("Acme", 4), ("Bolt", 3)])
    rows("SELECT CrossJoin({[channel].[web]}, [time].[year].Members) ON 0 FROM sales_cube WHERE [Measures].[orders]",
         [(2, 2)])
    # Errors: their kinds and where they point.
    raises(lambda: q("SELECT [time].[nope].Children ON 0 FROM sales_cube"), "unknown member [time].[nope]")
    raises(lambda: q("SELECT [Measures].[nope] ON 0 FROM sales_cube"), "unknown measure")
    raises(lambda: q("SELECT [Measures].[revenue] ON 0 FROM nowhere WHERE [x]"), "unknown cube")
    raises(lambda: q("SELECT [time].[year].Members ON 0, [time].[2023] ON 1 FROM sales_cube"), "used twice")
    raises(lambda: q("SELECT [time].[year].Members ON 0 FROM sales_cube WHERE [time].[2023]"), "used twice")
    raises(lambda: q("SELECT [time].[year].Members ON 1 FROM sales_cube"), "axis 0")
    raises(lambda: q("SELECT Frob([time]) ON 0 FROM sales_cube"), "unknown function")
    raises(lambda: q("SELECT TopCount([time].[year].Members) ON 0 FROM sales_cube"), "wrong number of arguments")
    raises(lambda: q("WITH MEMBER [Measures].[x] AS [Measures].[x] + 1 SELECT [Measures].[x] ON 0 FROM sales_cube"),
           "too deeply")
    raises(lambda: q("WITH SET [s] AS [s] SELECT [s] ON 0 FROM sales_cube"), "refers to itself")
    raises(lambda: q("SELECT {[time].[2023], [Measures].[units]} ON 0 FROM sales_cube"), "same hierarchies")
    raises(lambda: q("SELECT [time].[year].Members * [time].[quarter].Members ON 0 FROM sales_cube"),
           "hierarchy twice")
    raises(lambda: q("WITH MEMBER [Measures].[x] AS [Measures].[revenue] SELECT [Measures].[x] ON 0 FROM "
                     "sales_cube WHERE {[Measures].[x], [Measures].[units]}"), "only the cube's own")
    raises(lambda: q("WITH MEMBER [time].[a] AS Aggregate({[time].[2023], [time].[2024]}, [Measures].[avg_price]) "
                     "SELECT [time].[a] ON 0 FROM sales_cube WHERE [Measures].[avg_price]"), "cannot combine")
    # x / 0 is empty; empty + 1 is 1; NULL = 0 is true.
    rows("WITH MEMBER [Measures].[d] AS 1 / 0 MEMBER [Measures].[e] AS ([Measures].[units], [time].[2024].[Q1]."
         "[Jan].Lead(5)) + 1 MEMBER [Measures].[z] AS IIf(NULL = 0, 1, 2) "
         "SELECT {[Measures].[d], [Measures].[e], [Measures].[z]} ON 0 FROM sales_cube",
         [(None, 1, 1)])
    # Regressions and statistics of two series over a set: y revenue, x
    # units of the months (350.50, 3), (30, 3), (120, 1), (15.25, 5) and
    # (345, 3): Sxy = -209.5, Sxx = 8, n = 5, means 3 and 172.15.
    syy = sum((y - 172.15) ** 2 for y in (350.5, 30, 120, 15.25, 345))
    months = "[time].[month].Members"
    rows("WITH MEMBER [Measures].[c] AS Correlation(%s, [Measures].[revenue], [Measures].[units]) "
         "MEMBER [Measures].[cv] AS Covariance(%s, [Measures].[revenue], [Measures].[units]) "
         "MEMBER [Measures].[cn] AS CovarianceN(%s, [Measures].[revenue], [Measures].[units]) "
         "SELECT {[Measures].[c], [Measures].[cv], [Measures].[cn]} ON 0 FROM sales_cube" % (months, months, months),
         [(-209.5 / (8 * syy) ** 0.5, -209.5 / 5, -209.5 / 4)])
    slope = -209.5 / 8
    rows("WITH MEMBER [Measures].[s] AS LinRegSlope(%s, [Measures].[revenue], [Measures].[units]) "
         "MEMBER [Measures].[i] AS LinRegIntercept(%s, [Measures].[revenue], [Measures].[units]) "
         "MEMBER [Measures].[r2] AS LinRegR2(%s, [Measures].[revenue], [Measures].[units]) "
         "MEMBER [Measures].[v] AS LinRegVariance(%s, [Measures].[revenue], [Measures].[units]) "
         "MEMBER [Measures].[p] AS LinRegPoint(4, %s, [Measures].[revenue], [Measures].[units]) "
         "SELECT {[Measures].[s], [Measures].[i], [Measures].[r2], [Measures].[v], [Measures].[p]} ON 0 "
         "FROM sales_cube" % ((months,) * 5),
         [(slope, 172.15 - slope * 3, 209.5 ** 2 / (8 * syy), (syy - slope * -209.5) / 3,
           slope * 4 + 172.15 - slope * 3)])
    # Without an x, the cells' values: here the units of each (month, units).
    rows("WITH MEMBER [Measures].[s] AS LinRegSlope(%s * {[Measures].[units]}, [Measures].[revenue]) "
         "SELECT [Measures].[s] ON 0 FROM sales_cube" % months, [(slope,)])
    rows("WITH MEMBER [Measures].[s] AS LinRegSlope({[time].[2023].[Q1].[Jan]}, [Measures].[revenue], "
         "[Measures].[units]) MEMBER [Measures].[c] AS Correlation({[time].[2023].[Q1].[Jan], [time].[2023].[Q1]."
         "[Feb]}, [Measures].[revenue], [Measures].[units]) SELECT {[Measures].[s], [Measures].[c]} ON 0 "
         "FROM sales_cube", [(None, None)])
    rows("WITH MEMBER [Measures].[d] AS DistinctCount({[time].[2023], [time].[2023], [time].[2024], "
         "[time].[2024].[Q1]} * {[Measures].[revenue]}) SELECT [Measures].[d] ON 0, [channel].[channel].[channel]."
         "Members ON 1 FROM sales_cube WHERE [product].[category].[Gear]", [("store", 1), ("web", 3)])
    # The drills.
    rows("SELECT [Measures].[revenue] ON 0, DrilldownLevelTop([time].[year].Members, 1) ON 1 FROM sales_cube",
         [(2023, None, D("500.50")), (2023, "Q1", D("380.50")), (2024, None, D("360.25")),
          (2024, "Q2", D("345.00"))])
    rows("SELECT [Measures].[revenue] ON 0, DrilldownLevelBottom([time].[year].Members, 1, , [Measures].[units]) "
         "ON 1 FROM sales_cube", [(2023, None, D("500.50")), (2023, "Q2", D("120.00")), (2024, None, D("360.25")),
                                  (2024, "Q2", D("345.00"))])
    rows("SELECT [Measures].[units] ON 0, DrilldownLevelTop({[time].[2023]}, 5, [time].[quarter]) ON 1 "
         "FROM sales_cube", [(2023, 7)])
    rows("SELECT [Measures].[revenue] ON 0, DrilldownMemberTop({[time].[2023], [time].[2024]}, {[time].[2024]}, 1) "
         "ON 1 FROM sales_cube", [(2023, None, D("500.50")), (2024, None, D("360.25")), (2024, "Q2", D("345.00"))])
    rows("SELECT [Measures].[revenue] ON 0, DrilldownMemberBottom({[time].[2023]}, {[time].[2023], "
         "[time].[2023].[Q1]}, 1, [Measures].[revenue], , RECURSIVE) ON 1 FROM sales_cube",
         [(2023, None, D("500.50")), (2023, "Q2", D("120.00"))])
    rows("SELECT [Measures].[revenue] ON 0, DrilldownMemberTop({[time].[2023]}, {[time].[2023], "
         "[time].[2023].[Q1]}, 1, [Measures].[revenue], , RECURSIVE) ON 1 FROM sales_cube",
         [(2023, None, None, D("500.50")), (2023, "Q1", None, D("380.50")), (2023, "Q1", "Jan", D("350.50"))])
    rows("SELECT [Measures].[revenue] ON 0, DrilldownMember({[time].[2023]}, {[time].[2023], [time].[2023].[Q1]}, "
         "RECURSIVE) ON 1 FROM sales_cube",
         [(2023, None, None, D("500.50")), (2023, "Q1", None, D("380.50")), (2023, "Q1", "Jan", D("350.50")),
          (2023, "Q1", "Feb", D("30.00")), (2023, "Q2", None, D("120.00"))])
    jan = "{[time].[2023], [time].[2023].[Q1], [time].[2023].[Q1].[Jan], [time].[2024]}"
    rows("SELECT [Measures].[revenue] ON 0, DrillupLevel(%s) ON 1 FROM sales_cube" % jan,
         [(2023, None, D("500.50")), (2023, "Q1", D("380.50")), (2024, None, D("360.25"))])
    rows("SELECT [Measures].[revenue] ON 0, DrillupLevel(%s, [time].[year]) ON 1 FROM sales_cube" % jan,
         [(2023, D("500.50")), (2024, D("360.25"))])
    rows("SELECT [Measures].[orders] ON 0, DrillupLevel({[time].[2023].[Q1], [time].[2023].[Q1].[Jan]}, "
         "[time].[year]) ON 1 FROM sales_cube", [(2023, "Q1", None, 3), (2023, "Q1", "Jan", 2)])
    rows("SELECT [Measures].[revenue] ON 0, DrillupMember({[time].[2023], [time].[2023].[Q1], [time].[2023].[Q2], "
         "[time].[2024], [time].[2024].[Q1], [time].[2023].[Q1].[Jan]}, {[time].[2023]}) ON 1 FROM sales_cube",
         [(2023, None, None, D("500.50")), (2024, None, None, D("360.25")), (2024, "Q1", None, D("15.25")),
          (2023, "Q1", "Jan", D("350.50"))])
    rows("SELECT [Measures].[revenue] ON 0, ToggleDrillState({[time].[2023], [time].[2023].[Q1], [time].[2024]}, "
         "{[time].[2023], [time].[2024]}) ON 1 FROM sales_cube",
         [(2023, None, D("500.50")), (2024, None, D("360.25")), (2024, "Q1", D("15.25")), (2024, "Q2", D("345.00"))])
    # Exists: the dimension's rows, or the facts with a measure group named.
    rows("SELECT [Measures].[revenue] ON 0, Exists([product].[brand].[brand].Members, "
         "{[product].[category].[Bikes].[Road]}) ON 1 FROM sales_cube", [("Acme", D("295.00"))])
    rows("SELECT [Measures].[orders] ON 0, Exists([product].[category].[name].Members, {[time].[2024]}, 'sales') "
         "ON 1 FROM sales_cube", [("Bikes", "Mountain", "M200", 2), ("Gear", "Gloves", "G1", 1),
                                  ("Gear", "Helmets", "H1", 2)])
    rows("SELECT [Measures].[orders] ON 0, Exists([product].[category].[name].Members, {[time].[2024]}) ON 1 "
         "FROM sales_cube", [("Bikes", "Mountain", "M200", 2), ("Bikes", "Road", "R100", 2),
                             ("Gear", "Gloves", "G1", 1), ("Gear", "Helmets", "H1", 2)])
    rows("SELECT [Measures].[orders] ON 0, Exists([time].[month].Members, {[channel].[store]} * "
         "{[product].[brand].[Acme]}, 'sales') ON 1 FROM sales_cube", [(2023, "Q2", "Apr", 1), (2024, "Q2", "May", 2)])
    rows("SELECT [Measures].[orders] ON 0, Exists([product].[brand].[brand].Members, , 'sales') ON 1 "
         "FROM sales_cube", [("Acme", 4), ("Bolt", 3)])
    rows("SELECT [Measures].[orders] ON 0, Exists([product].[brand].[brand].Members, {}) ON 1 FROM sales_cube", [])
    # Members and sets more.
    rows("SELECT [Measures].[revenue] ON 0, Leaves([time].[2023]) ON 1 FROM sales_cube",
         [(2023, "Q1", "Jan", D("350.50")), (2023, "Q1", "Feb", D("30.00")), (2023, "Q2", "Apr", D("120.00"))])
    rows("SELECT [Measures].[orders] ON 0, Leaves([product].[brand]) ON 1 FROM sales_cube", [("Acme", 4), ("Bolt", 3)])
    rows("WITH MEMBER [Measures].[m] AS MemberToStr([time].[2023].[Q1]) MEMBER [Measures].[v] AS "
         "ValidMeasure(([Measures].[units], [time].[2024])) SELECT {[Measures].[m], [Measures].[v]} ON 0 "
         "FROM sales_cube", [("[time].[2023].[Q1]", 8)])
    rows("SELECT [Measures].[revenue] ON 0, Unorder(NameToSet('[time].[2024]')) ON 1 FROM sales_cube",
         [(2024, D("360.25"))])
    rows("SELECT [Measures].[revenue] ON 0 FROM sales_cube WHERE Root([time])", [(D("860.75"),)])
    rows("SELECT [Measures].[orders] ON 0 FROM sales_cube WHERE Root()", [(7,)])
    check(q("WITH MEMBER [Measures].[u] AS UserName() SELECT [Measures].[u] ON 0 FROM sales_cube")[0][0] ==
          q("SELECT current_user")[0][0], "UserName")
    raises(lambda: q("WITH MEMBER [Measures].[x] AS IIf([Measures].[units] > 1, Error('too many units'), 0) "
                     "SELECT [Measures].[x] ON 0 FROM sales_cube"), "too many units")
    q("CREATE CUBE twin ON sales (DIMENSION product FROM products KEY product_id REFERENCES id HIERARCHY a "
      "LEVELS (cat, sub) HIERARCHY b LEVELS (cat AS kind, sub AS part), MEASURE revenue AS SUM(amount))")
    rows("SELECT [Measures].[revenue] ON 0, {LinkMember([product].[a].[Bikes].[Road], [product].[b]), "
         "LinkMember([product].[a].[Gear], [product].[b])} ON 1 FROM twin",
         [("Bikes", "Road", D("220.00")), ("Gear", None, D("90.25"))])
    q("DROP CUBE twin")
    # Two languages: SET language = mdx reads a bare cube's name; SQL in it stays SQL.
    q("SET language = mdx")
    rows("SELECT FROM sales_cube", [(D("860.75"),)])
    rows("SELECT FROM sales_cube WHERE [Measures].[orders]", [(7,)])
    raises(lambda: q("SELECT count(*) FROM sales"), "expected")
    q("CREATE TABLE in_mdx (a int)")
    q("DROP TABLE in_mdx")
    q("SET language = sql")
    raises(lambda: q("SELECT FROM sales_cube"), ("unknown", "column"))
    # EXPLAIN: the SQL each pass ran.
    plan = q("EXPLAIN SELECT [Measures].[revenue] ON 0, [time].[year].Members ON 1 FROM sales_cube")
    check(plan[0][0].startswith("MDX: 2 passes, 2 SQL queries"), plan)
    check(any("GROUP BY" in r[0] for r in plan), plan)
    # DRILLTHROUGH: the fact rows under one cell, the fact's columns or RETURN's.
    def drill(text, want):
        same_rows(sorted_rows(q(text)), sorted_rows(want), text)

    drill("DRILLTHROUGH SELECT FROM sales_cube WHERE ([time].[2024], [channel].[web])",
          [(4, 4, "web", D("15.25"), 5), (5, 2, "web", D("300.00"), 1)])
    drill("DRILLTHROUGH SELECT [Measures].[units] ON 0, [product].[category].[Gear] ON 1 FROM sales_cube "
          "WHERE [time].[2023] RETURN [time].[month], Key([time].[month]), [product].[name], "
          "[product].[brand].[brand], [Measures].[units], [Measures].[orders], [Measures].[avg_price]",
          [("Feb", 2, "H1", "Acme", 3, 1, D("30.00"))])
    drill("DRILLTHROUGH SELECT FROM sales_cube WHERE {[time].[2023].[Q2], [time].[2024].[Q1]} "
          "RETURN [channel].[channel], Caption([time].[quarter]), [Measures].[revenue]",
          [("store", "Q2", D("120.00")), ("web", "Q1", D("15.25"))])
    drill("DRILLTHROUGH SELECT FROM sales_cube WHERE {[product].[category].[Bikes]} * {[channel].[web], "
          "[channel].[store]} RETURN [product].[name]", [("R100",), ("M200",), ("R100",), ("M200",)])
    drill("DRILLTHROUGH SELECT {} ON 0 FROM sales_cube", [])
    drill("DRILLTHROUGH WITH SET [late] AS {[time].[2024].[Q2]} SELECT [late] ON 0 FROM sales_cube "
          "RETURN [time].[year]", [(2024,), (2024,)])
    raises(lambda: q("WITH SET [late] AS {[time].[2024]} DRILLTHROUGH SELECT [late] ON 0 FROM sales_cube"),
           "expected SELECT")
    check(len(q("DRILLTHROUGH MAXROWS 2 SELECT FROM sales_cube RETURN [Measures].[units]")) == 2, "MAXROWS")
    check(len(q("DRILLTHROUGH MAXROWS 0 FIRSTROWSET 1 SELECT FROM sales_cube")) == 7, "MAXROWS 0: every row")
    raises(lambda: q("DRILLTHROUGH SELECT [time].[year].Members ON 0 FROM sales_cube"), "one cell")
    raises(lambda: q("DRILLTHROUGH WITH MEMBER [time].[x] AS 1 SELECT [time].[x] ON 0 FROM sales_cube"),
           "calculated")
    raises(lambda: q("DRILLTHROUGH SELECT FROM sales_cube RETURN [Measures].[channels]"), "COUNT of a column")
    raises(lambda: q("DRILLTHROUGH SELECT FROM sales_cube RETURN [time].[2023]"), "RETURN")
    drill("DRILLTHROUGH SELECT FROM sales_cube WHERE [time].[2023].[Q1] RETURN [time], Key([product])",
          [("Jan", "R100"), ("Jan", "M200"), ("Feb", "H1")])
    raises(lambda: q("DRILLTHROUGH MAXROWS x SELECT FROM sales_cube"), "row count")
    plan = q("EXPLAIN DRILLTHROUGH SELECT FROM sales_cube WHERE [time].[2023] RETURN [product].[name]")
    check(plan[-1][0].startswith("drillthrough: SELECT") and "LEFT JOIN" in plan[-1][0], plan)
    db.close()


def ddl(dsadb):
    work = tempfile.mkdtemp(prefix="dsadb-mdx-")
    try:
        db = dsadb.connect()
        run_script(db, SCHEMA)
        q = db.execute
        raises(lambda: q("CREATE CUBE c ON sales (DIMENSION t LEVELS (channel))"), "needs a measure")
        raises(lambda: q("CREATE CUBE c ON sales (MEASURE a AS SUM(qty), MEASURE A AS COUNT(*))"), "same name")
        raises(lambda: q("CREATE CUBE c ON sales (DIMENSION d LEVELS (channel), DIMENSION D LEVELS (qty), "
                         "MEASURE a AS SUM(qty))"), "same name")
        raises(lambda: q("CREATE CUBE c ON sales (DIMENSION measures LEVELS (channel), MEASURE a AS SUM(qty))"),
               "Measures")
        raises(lambda: q("CREATE CUBE c ON sales (DIMENSION d LEVELS (channel AS all), MEASURE a AS SUM(qty))"),
               "All")
        raises(lambda: q("CREATE CUBE c ON sales (DIMENSION d LEVELS (upper(channel)), MEASURE a AS SUM(qty))"),
               "needs AS")
        raises(lambda: q("CREATE CUBE c ON sales (DIMENSION d LEVELS (nope), MEASURE a AS SUM(qty))"), "unknown column")
        raises(lambda: q("CREATE CUBE c ON sales (MEASURE a AS qty)"), ("grouped", "aggregate"))
        raises(lambda: q("CREATE CUBE c ON nowhere (MEASURE a AS COUNT(*))"), ("unknown", "nowhere"))
        raises(lambda: q("CREATE CUBE c ON sales (DIMENSION d FROM dates KEY date_id REFERENCES nope LEVELS (y), "
                         "MEASURE a AS COUNT(*))"), "unknown column")
        raises(lambda: q("CREATE CUBE c ON sales (DIMENSION d FROM dates KEY (date_id, qty) REFERENCES id LEVELS (y),"
                         " MEASURE a AS COUNT(*))"), "different numbers")
        raises(lambda: q("CREATE CUBE c ON sales (DIMENSION d LEVELS (channel), MEASURE a AS SUM(qty)) extra"),
               "unexpected text")
        raises(lambda: q("CREATE CUBE c ON sales (DIMENSION d LEVELS (channel), MEASURE a AS SUM(qty) + ?)"),
               "parameters")
        raises(lambda: q("CREATE CUBE sales_cube ON sales (MEASURE a AS COUNT(*))"), "already exists")
        q("CREATE CUBE IF NOT EXISTS sales_cube ON sales (MEASURE a AS COUNT(*))")
        same_rows(q("SELECT FROM [sales_cube]"), [(D("860.75"),)], "kept")
        # An expression level with a comment and odd spacing, kept as one piece.
        q("CREATE CUBE c2 ON sales (DIMENSION d LEVELS (upper( channel ) /* c */ AS ch, qty % 2 AS parity), "
          "MEASURE a AS SUM(qty) -- units\n, MEASURE \"Big Orders\" AS COUNT(*) FILTER (WHERE amount > 100))")
        same_rows(q("SELECT {[Measures].[a], [Measures].[Big Orders]} ON 0, [d].[ch].Members ON 1 FROM c2"),
                  [("STORE", 5, 2), ("WEB", 10, 1)], "expression levels")
        same_rows(q("SELECT [Measures].[a] ON 0, [d].[STORE].Children ON 1 FROM c2"),
                  [("STORE", 0, 4), ("STORE", 1, 1)], "children of an expression level")
        # A prepared MDX statement prepares again when its cube is replaced.
        text = "SELECT [Measures].Members ON 0 FROM c2"
        same_rows(q(text), [(15, 3)], "before")
        q("CREATE OR REPLACE CUBE c2 ON sales (MEASURE a AS SUM(qty) * 10)")
        same_rows(q(text), [(150,)], "after OR REPLACE")
        q("DROP CUBE c2")
        raises(lambda: q(text), "unknown cube")
        raises(lambda: q("DROP CUBE c2"), "unknown cube")
        q("DROP CUBE IF EXISTS c2, also_missing")
        # CALCULATED MEASURE: every query's; a query's member of the name hides it.
        raises(lambda: q("CREATE CUBE c3 ON sales (MEASURE a AS SUM(qty), CALCULATED MEASURE a AS '1')"),
               "same name")
        raises(lambda: q("CREATE CUBE c3 ON sales (MEASURE a AS SUM(qty), CALCULATED MEASURE b AS '1 +')"),
               "expected")
        raises(lambda: q("CREATE CUBE c3 ON sales (MEASURE a AS SUM(qty), CALCULATED MEASURE b AS 1)"),
               "as a string")
        raises(lambda: q("CREATE CUBE c3 ON sales (CALCULATED MEASURE b AS '1', DIMENSION d LEVELS (channel), "
                         "MEASURE a AS SUM(qty))"), "before measures")
        q("CREATE CUBE c3 ON sales (DIMENSION channel LEVELS (channel), MEASURE revenue AS SUM(amount), "
          "MEASURE units AS SUM(qty), CALCULATED MEASURE price AS '[Measures].[revenue] / [Measures].[units]', "
          "CALCULATED MEASURE \"Share of All\" AS '[Measures].[revenue] / ([Measures].[revenue], "
          "[channel].[All])' SOLVE_ORDER -2)")
        same_rows(q("SELECT {[Measures].[price], [Measures].[Share of All]} ON 0, "
                    "[channel].[channel].[channel].Members ON 1 FROM c3"),
                  [("store", 83.1, 415.5 / 860.75), ("web", 44.525, 445.25 / 860.75)], "cube measures")
        same_rows(q("SELECT [Measures].Members ON 0 FROM c3"), [(D("860.75"), 15)], "Members: the stored ones")
        same_rows(q("SELECT [Measures].AllMembers ON 0 FROM c3"), [(D("860.75"), 15, 860.75 / 15, 1)], "AllMembers")
        same_rows(q("WITH MEMBER [Measures].[price] AS 7 SELECT [Measures].AllMembers ON 0 FROM c3"),
                  [(D("860.75"), 15, 7, 1)], "hidden by the query's")
        same_rows(q("SELECT measures FROM dsadb_cubes WHERE cube_name = 'c3'"), [("revenue, units, price, "
                                                                               "Share of All",)], "listed")
        text = "SELECT [Measures].[price] ON 0 FROM c3"
        same_rows(q(text), [(860.75 / 15,)], "before")
        q("CREATE OR REPLACE CUBE c3 ON sales (MEASURE units AS SUM(qty), CALCULATED MEASURE price AS "
          "'[Measures].[units] * 100' SOLVE_ORDER 3, CALCULATED MEASURE broken AS '[Measures].[nope]')")
        same_rows(q(text), [(1500,)], "after OR REPLACE")
        raises(lambda: q("SELECT [Measures].[broken] ON 0 FROM c3"), "unknown measure")
        # A formula in an E'' string reads its escapes as PostgreSQL does.
        q("CREATE CUBE c4 ON sales (MEASURE units AS SUM(qty), CALCULATED MEASURE e AS "
          "E'\"\\u00e9\\x41\\101\\\\\" ||\\n\\tCStr([Measures].[units])')")
        same_rows(q("SELECT [Measures].[e] ON 0 FROM c4"), [("\u00e9AA\\15",)], "escapes")
        q("DROP CUBE c4")
        # Ownership: another role reads with its own privileges.
        q("CREATE ROLE analyst")
        q("GRANT SELECT ON sales TO analyst")
        q("SET SESSION AUTHORIZATION analyst")
        raises(lambda: q("SELECT [time].[year].Members ON 0 FROM sales_cube"), ("permission", "denied", "privilege"))
        same_rows(q("SELECT [channel].[channel].[channel].Members ON 0 FROM sales_cube"),
                  [(D("415.50"), D("445.25"))], "channel alone")
        raises(lambda: q("DROP CUBE sales_cube"), "owner")
        raises(lambda: q("CREATE CUBE mine ON sales (DIMENSION t FROM dates KEY date_id REFERENCES id LEVELS (y), "
                         "MEASURE a AS COUNT(*))"), ("permission", "denied", "privilege"))
        q("CREATE CUBE mine ON sales (DIMENSION ch LEVELS (channel), MEASURE a AS COUNT(*))")
        same_rows(q("SELECT [ch].[ch].[channel].Members ON 0 FROM mine"), [(3, 4)], "the analyst's cube")
        q("SET SESSION AUTHORIZATION DEFAULT")
        q("DROP CUBE mine")
        # A dump makes the cubes again; a directory keeps them.
        text = db.dump()
        check("CREATE CUBE \"sales_cube\" ON \"sales\"" in text, text[-600:])
        check("CALCULATED MEASURE \"price\" AS '[Measures].[units] * 100' SOLVE_ORDER 3" in text, text[-600:])
        db2 = dsadb.connect()
        for statement in text.split(";\n"):
            statement = "\n".join(line for line in statement.split("\n") if not line.startswith("--"))
            if statement.strip():
                db2.execute(statement)
        same_rows(db2.execute("SELECT [Measures].[revenue] ON 0, [product].[brand].[brand].Members ON 1 "
                              "FROM sales_cube"), [("Acme", D("295.00")), ("Bolt", D("565.75"))], "restored")
        same_rows(db2.execute("SELECT [Measures].[price] ON 0 FROM c3"), [(1500,)], "restored measures")
        db2.close()
        path = os.path.join(work, "d")
        live = dsadb.connect(live=path)
        run_script(live, SCHEMA)
        live.close()
        live = dsadb.connect(live=path)
        same_rows(live.execute("SELECT [Measures].[orders] ON 0, [time].[year].Members ON 1 FROM sales_cube"),
                  [(2023, 4), (2024, 3)], "reopened")
        live.close()
        db.close()
    finally:
        shutil.rmtree(work, ignore_errors=True)


# ---- A model ------------------------------------------------------------------


class Level:
    def __init__(self, name, key, caption=None, order=None):
        self.name, self.key, self.caption, self.order = name, key, caption, order


class Hier:
    def __init__(self, dim, name, levels, table, default):
        self.dim, self.name, self.levels, self.table, self.default = dim, name, levels, table, default

    def path(self, row):
        return tuple(l.key(row) for l in self.levels)

    def build(self, rows):
        self.children = {(): []}
        self.caption = {(): "All"}
        self.order = {}
        seen = set()
        for row in rows:
            p = self.path(row)
            for d in range(1, len(p) + 1):
                q = p[:d]
                if q in seen:
                    continue
                seen.add(q)
                lv = self.levels[d - 1]
                self.caption[q] = lv.caption(row) if lv.caption else q[-1]
                self.order[q] = lv.order(row) if lv.order else q[-1]
                self.children.setdefault(q[:-1], []).append(q)
                self.children.setdefault(q, [])

        def key(q):
            o, k = self.order[q], q[-1]
            return (o is None, o if o is not None else 0, k is None, k if k is not None else 0)

        for p in self.children:
            self.children[p].sort(key=key)
        self.levels_order = [[()]]
        for d in range(1, len(self.levels) + 1):
            self.levels_order.append([c for p in self.levels_order[d - 1] for c in self.children[p]])
        self.preorder = []

        def walk(p):
            self.preorder.append(p)
            for c in self.children[p]:
                walk(c)
        walk(())

    def unique(self, p):
        head = "[%s]" % self.dim if self.default else "[%s].[%s]" % (self.dim, self.name)
        if not p:
            return head + ".[All]"
        return head + "".join(".&[%s]" % ("" if k is None else k) for k in p)

    def text(self, p):
        return "[%s].[%s]" % (self.dim, self.name)


class Model:
    def __init__(self, rng):
        self.rng = rng
        regions = ["North", "South", "East"][: rng.randint(1, 3)]
        self.geo = []
        gid = 1
        for r in regions:
            for c in range(rng.randint(1, 3)):
                for t in range(rng.randint(1, 3)):
                    city = None if rng.random() < 0.1 else "%s-c%d-t%d" % (r, c, t)
                    self.geo.append({"id": gid, "region": r, "country": "%s-c%d" % (r, c), "city": city})
                    gid += 1
        self.prod = []
        for pid in range(1, rng.randint(2, 7)):
            self.prod.append({"id": pid, "cat": rng.choice(["A", "B", "C"]), "sub": rng.randint(1, 3),
                              "brand": rng.choice(["x", "y", None])})
        self.day = []
        for did, (y, m) in enumerate([(y, m) for y in (2021, 2022, 2023) for m in (1, 2, 3, 12)
                                      if rng.random() < 0.8], 1):
            self.day.append({"id": did, "y": y, "m": m, "mname": "M%02d" % m})
        chans = ["web", "store", "phone", None]
        self.fact = []
        for _ in range(rng.randint(5, 60)):
            g = rng.choice([g["id"] for g in self.geo] + [999, None])
            p = rng.choice([p["id"] for p in self.prod])
            d = rng.choice([d["id"] for d in self.day] or [None])
            self.fact.append({"gid": g, "pid": p, "did": d, "chan": rng.choice(chans),
                              "amt": None if rng.random() < 0.1 else D(rng.randint(-500, 5000)) / 100,
                              "qty": rng.randint(0, 9)})
        self.dims = {"geo": ("geo", "gid", {g["id"]: g for g in self.geo}),
                     "prod": ("prod", "pid", {p["id"]: p for p in self.prod}),
                     "day": ("day", "did", {d["id"]: d for d in self.day}),
                     "chan": (None, None, None)}
        self.hiers = [
            Hier("geo", "geo", [Level("region", lambda r: r["region"]), Level("country", lambda r: r["country"]),
                                Level("city", lambda r: r["city"])], "geo", True),
            Hier("prod", "main", [Level("cat", lambda r: r["cat"]), Level("sub", lambda r: r["sub"])], "prod", True),
            Hier("prod", "brand", [Level("brand", lambda r: r["brand"])], "prod", False),
            Hier("day", "day", [Level("year", lambda r: r["y"]),
                                Level("month", lambda r: r["m"], lambda r: r["mname"], lambda r: -r["m"])],
                 "day", True),
            Hier("chan", "chan", [Level("chan", lambda r: r["chan"])], None, True),
        ]
        for h in self.hiers:
            h.build(self.dims[h.dim][2].values() if h.table else self.fact)
        self.measures = ["rev", "q", "n", "lo", "hi", "avgq", "dc", "cq"]
        # Aggregates the cells may be read from (the same answers).
        self.aggregates = [a for a in AGGREGATES if rng.random() < 0.5] if rng.random() < 0.6 else []

    def sql(self):
        out = ["CREATE TABLE geo (id int PRIMARY KEY, region text, country text, city text)",
               "CREATE TABLE prod (id int PRIMARY KEY, cat text, sub int, brand text)",
               "CREATE TABLE day (id int PRIMARY KEY, y int, m int, mname text)",
               "CREATE TABLE fact (gid int, pid int, did int, chan text, amt decimal(10,2), qty int)"]

        def lit(v):
            return "NULL" if v is None else "'%s'" % v if isinstance(v, str) else str(v)

        for name, rows, cols in (("geo", self.geo, ["id", "region", "country", "city"]),
                                 ("prod", self.prod, ["id", "cat", "sub", "brand"]),
                                 ("day", self.day, ["id", "y", "m", "mname"]),
                                 ("fact", self.fact, ["gid", "pid", "did", "chan", "amt", "qty"])):
            if rows:
                out.append("INSERT INTO %s VALUES %s" % (name, ", ".join(
                    "(%s)" % ", ".join(lit(r[c]) for c in cols) for r in rows)))
        out.append("CREATE CUBE m ON fact (DIMENSION geo FROM geo KEY gid REFERENCES id LEVELS (region, country, city),"
                   " DIMENSION prod FROM prod KEY pid REFERENCES id HIERARCHY main LEVELS (cat, sub) "
                   "HIERARCHY brand LEVELS (brand), DIMENSION day FROM day KEY did REFERENCES id LEVELS (y AS year "
                   "TYPE YEARS, m AS month CAPTION mname ORDER BY -m TYPE MONTHS), DIMENSION chan LEVELS (chan), "
                   "MEASURE rev AS SUM(amt), "
                   "MEASURE q AS SUM(qty), MEASURE n AS COUNT(*), MEASURE lo AS MIN(amt), MEASURE hi AS MAX(qty), "
                   "MEASURE avgq AS AVG(qty), MEASURE dc AS COUNT(DISTINCT chan), "
                   "CALCULATED MEASURE cq AS '[Measures].[q] * 2 + [Measures].[n]'%s)" %
                   "".join(", AGGREGATE " + a for a in self.aggregates))
        return out

    def more_facts(self, db):
        """New facts on members that exist: the aggregates keep them."""
        rows = []
        for _ in range(self.rng.randint(1, 6)):
            f = dict(self.rng.choice(self.fact))
            f["amt"] = None if self.rng.random() < 0.1 else D(self.rng.randint(-500, 5000)) / 100
            f["qty"] = self.rng.randint(0, 9)
            rows.append(f)

        def lit(v):
            return "NULL" if v is None else "'%s'" % v if isinstance(v, str) else str(v)

        db.execute("INSERT INTO fact VALUES " + ", ".join(
            "(%s)" % ", ".join(lit(f[c]) for c in ["gid", "pid", "did", "chan", "amt", "qty"]) for f in rows))
        self.fact.extend(rows)

    # A hierarchy's row of a fact: the fact itself, its dimension's row or None.
    def row_of(self, h, f):
        table, fk, byid = self.dims[h.dim]
        return f if table is None else byid.get(f[fk]) if f[fk] is not None else None

    # The cell's fact rows: those matching every constrained hierarchy.
    def rows_of(self, ctx):
        rows = []
        space = ctx.get("space")
        for f in self.fact:
            ok = True
            if space is not None:
                row = self.row_of(space[0], f)
                if row is None or not any(space[0].path(row)[:len(x)] == x for x in space[1]):
                    continue
            for h in self.hiers:
                m = ctx.get(h)
                if m is None or m == ():
                    continue
                table, fk, byid = self.dims[h.dim]
                row = f if table is None else byid.get(f[fk]) if f[fk] is not None else None
                if row is None:
                    ok = False
                    break
                p = h.path(row)
                paths = m[1] if isinstance(m, tuple) and m and m[0] == "agg" else [m]
                if not any(p[:len(x)] == x for x in paths):
                    ok = False
                    break
            if ok:
                rows.append(f)
        return rows

    def value(self, ctx, measure):
        rows = self.rows_of(ctx)
        if not rows:
            # Empty, but empty * 2 is 0: an empty operand counts as 0 beside a value.
            return 0 if measure == "cq" else None
        amts = [f["amt"] for f in rows if f["amt"] is not None]
        if measure == "rev":
            return sum(amts) if amts else None
        if measure == "q":
            return sum(f["qty"] for f in rows)
        if measure == "n":
            return len(rows)
        if measure == "lo":
            return min(amts) if amts else None
        if measure == "hi":
            return max(f["qty"] for f in rows)
        if measure == "avgq":
            return D(sum(f["qty"] for f in rows)) / len(rows)
        if measure == "dc":
            return len(set(f["chan"] for f in rows if f["chan"] is not None))
        if measure == "cq":
            return 2 * sum(f["qty"] for f in rows) + len(rows)
        raise ValueError(measure)


AGGREGATES = ["by_country (geo.country, day.year)", "by_cat (prod.main.cat, chan.chan)",
              "fine (geo.city, prod.main.sub, prod.brand.brand, day.month, chan.chan)", "by_month (day.month)",
              "by_brand (prod.brand.brand)", "chans (chan.chan)", "places (geo.city)"]


def member_text(h, p):
    return h.unique(p)


def regression(fn, points, x0=None):
    """Correlation, Covariance, CovarianceN and the LinReg functions of
    (x, y) points, as the engine defines them."""
    n = len(points)
    if not n:
        return None
    mx = sum(x for x, _ in points) / n
    my = sum(y for _, y in points) / n
    sxx = sum((x - mx) * (x - mx) for x, _ in points)
    syy = sum((y - my) * (y - my) for _, y in points)
    sxy = sum((x - mx) * (y - my) for x, y in points)
    if fn == "Covariance":
        return sxy / n
    if fn == "CovarianceN":
        return sxy / (n - 1) if n > 1 else None
    if fn == "Correlation":
        return sxy / (sxx * syy) ** 0.5 if sxx > 0 and syy > 0 else None
    if not sxx > 0:
        return None
    slope = sxy / sxx
    if fn == "LinRegSlope":
        return slope
    if fn == "LinRegIntercept":
        return my - slope * mx
    if fn == "LinRegPoint":
        return slope * x0 + my - slope * mx
    if fn == "LinRegR2":
        return sxy * sxy / (sxx * syy) if syy > 0 else None
    sse = syy - slope * sxy
    return (sse if sse > 0 else 0.0) / (n - 2) if n > 2 else None


def is_under(a, b):
    """b is a descendant of a (key paths)."""
    return len(b) > len(a) and b[:len(a)] == a


def by_value(kids, vals, descending):
    """A stable sort by value, an empty value below every number."""
    def key(p):
        v = vals[p]
        return (0 if v is None else 1, v or 0)
    if descending:
        return sorted(kids, key=lambda p: (-key(p)[0], -key(p)[1]))
    return sorted(kids, key=key)


def random_query(model, rng):
    """An MDX query and the rows the model expects of it."""
    hs = model.hiers
    rows_h = rng.choice(hs)
    others = [h for h in hs if h.dim != rows_h.dim]
    measures = rng.sample(model.measures, rng.randint(1, 3))
    withs = []
    calc = None
    lag_shift = 0
    if rng.random() < 0.4:
        a, b = rng.sample(["rev", "q", "n", "hi"], 2)
        withs.append("MEMBER [Measures].[calc] AS [Measures].[%s] - [Measures].[%s]" % (a, b))
        calc = (a, b)
    # Rows: a set of rows_h's members (key paths), and its text; the
    # axis reads values in the slicer's context.
    kind = rng.choice(["level", "members", "children", "list", "desc", "top", "filter", "order", "cross", "flags",
                       "range", "setops", "head", "hierarchize", "lag", "drilltop", "drillup", "drillupmember",
                       "toggle", "drillrecursive", "exists", "leaves"])
    depth = rng.randint(1, len(rows_h.levels))
    level_members = rows_h.levels_order[depth]
    head = "[%s]" % rows_h.dim if rows_h.default else "[%s].[%s]" % (rows_h.dim, rows_h.name)
    level_text = "[%s].[%s].[%s]" % (rows_h.dim, rows_h.name, rows_h.levels[depth - 1].name)
    second = None
    if kind == "cross" and level_members:
        oh = rng.choice(others)
        od = rng.randint(1, len(oh.levels))
        second = (oh, list(oh.levels_order[od]), od)
    row_hiers = [rows_h] if second is None else [rows_h, second[0]]
    slicer = None
    slicer_text = ""
    free = [h for h in hs if h.dim not in [r.dim for r in row_hiers]]
    if free and rng.random() < 0.5:
        sh = rng.choice(free)
        candidates = [p for p in sh.preorder if p]
        if candidates:
            if rng.random() < 0.5:
                p = rng.choice(candidates)
                slicer = (sh, p)
                slicer_text = " WHERE %s" % member_text(sh, p)
            else:
                ps = rng.sample(candidates, min(2, len(candidates)))
                slicer = (sh, ("agg", ps))
                slicer_text = " WHERE {%s}" % ", ".join(member_text(sh, p) for p in ps)

    def sliced(ctx):
        if slicer:
            ctx[slicer[0]] = slicer[1]
        return ctx

    if kind == "level" or not level_members:
        text, members = level_text + ".Members", list(level_members)
    elif kind == "members":
        text, members = head + ".Members", list(rows_h.preorder)
    elif kind == "children":
        parent = rng.choice(rows_h.levels_order[depth - 1])
        text, members = member_text(rows_h, parent) + ".Children", list(rows_h.children[parent])
    elif kind == "list":
        members = rng.sample(level_members, min(len(level_members), rng.randint(1, 3)))
        text = "{%s}" % ", ".join(member_text(rows_h, m) for m in members)
    elif kind == "desc":
        top = rng.choice(rows_h.levels_order[1])
        members = [p for p in rows_h.preorder if p[:1] == top[:1] and len(p) == depth]
        text = "Descendants(%s, %s)" % (member_text(rows_h, top), level_text)
    elif kind in ("top", "filter", "order"):
        m = rng.choice(["q", "n", "hi"])
        vals = {p: model.value(sliced({rows_h: p}), m) for p in level_members}

        def sort_key(p):
            v = vals[p]
            return (0 if v is None else 1, v or 0)
        if kind == "top":
            k = rng.randint(1, 4)
            # A stable sort, descending: equal values keep the level's order.
            members = sorted(level_members, key=lambda p: (-sort_key(p)[0], -sort_key(p)[1]))[:k]
            text = "TopCount(%s.Members, %d, [Measures].[%s])" % (level_text, k, m)
        elif kind == "filter":
            t = rng.randint(0, 6)
            members = [p for p in level_members if (vals[p] or 0) > t]
            text = "Filter(%s.Members, [Measures].[%s] > %d)" % (level_text, m, t)
        else:
            members = sorted(level_members, key=sort_key)
            text = "Order(%s.Members, [Measures].[%s], BASC)" % (level_text, m)
    elif kind == "flags":
        top = rng.choice(rows_h.levels_order[1])
        flag = rng.choice(["SELF", "AFTER", "BEFORE", "SELF_AND_AFTER", "SELF_AND_BEFORE", "BEFORE_AND_AFTER",
                           "SELF_BEFORE_AFTER", "LEAVES"])
        under = [p for p in rows_h.preorder if p[:1] == top[:1] and len(p) >= 1]
        if flag == "LEAVES":
            members = [p for p in under if not rows_h.children[p] and len(p) <= depth]
        else:
            want = {"SELF": "s", "AFTER": "a", "BEFORE": "b", "SELF_AND_AFTER": "sa", "SELF_AND_BEFORE": "sb",
                    "BEFORE_AND_AFTER": "ba", "SELF_BEFORE_AFTER": "sba"}[flag]
            members = [p for p in under if ("s" in want and len(p) == depth) or ("a" in want and len(p) > depth) or
                       ("b" in want and len(p) < depth)]
        text = "Descendants(%s, %s, %s)" % (member_text(rows_h, top), level_text, flag)
    elif kind == "range":
        a, b = sorted(rng.sample(range(len(level_members)), 2) if len(level_members) > 1 else [0, 0])
        if rng.random() < 0.5:
            a, b = b, a
        members = level_members[min(a, b):max(a, b) + 1]
        text = "{%s : %s}" % (member_text(rows_h, level_members[a]), member_text(rows_h, level_members[b]))
    elif kind == "setops":
        x = rng.sample(level_members, min(len(level_members), rng.randint(1, 4)))
        y = rng.sample(level_members, min(len(level_members), rng.randint(1, 4)))
        op = rng.choice(["Union", "Except", "Intersect", "+", "-"])
        if op in ("Union", "+"):
            members = list(dict.fromkeys(x + y))
        elif op in ("Except", "-"):
            members = [m for m in dict.fromkeys(x) if m not in y]
        else:
            members = [m for m in dict.fromkeys(x) if m in y]
        xs = "{%s}" % ", ".join(member_text(rows_h, m) for m in x)
        ys = "{%s}" % ", ".join(member_text(rows_h, m) for m in y)
        text = "%s(%s, %s)" % (op, xs, ys) if op[0].isalpha() else "%s %s %s" % (xs, op, ys)
    elif kind == "head":
        f = rng.choice(["Head", "Tail", "Subset"])
        k = rng.randint(0, len(level_members) + 1)
        if f == "Head":
            members, text = level_members[:k], "Head(%s.Members, %d)" % (level_text, k)
        elif f == "Tail":
            members = level_members[len(level_members) - min(k, len(level_members)):]
            text = "Tail(%s.Members, %d)" % (level_text, k)
        else:
            start = rng.randint(0, len(level_members))
            members, text = level_members[start:start + k], "Subset(%s.Members, %d, %d)" % (level_text, start, k)
    elif kind == "hierarchize":
        pool = [p for p in rows_h.preorder if p]
        members = rng.sample(pool, min(len(pool), rng.randint(1, 5)))
        text = "Hierarchize({%s})" % ", ".join(member_text(rows_h, m) for m in members)
        members = sorted(members, key=rows_h.preorder.index)
    elif kind == "drilltop" and depth < len(rows_h.levels):
        m = rng.choice(["q", "n", "hi"])
        k = rng.randint(0, 3)
        bottom = rng.random() < 0.5
        members = []
        for p in level_members:
            members.append(p)
            kids = list(rows_h.children[p])
            vals = {c: model.value(sliced({rows_h: c}), m) for c in kids}
            members.extend(by_value(kids, vals, not bottom)[:k])
        text = "%s(%s.Members, %d, , [Measures].[%s])" % ("DrilldownLevelBottom" if bottom else "DrilldownLevelTop",
                                                          level_text, k, m)
    elif kind in ("drillup", "drillupmember", "toggle") and [p for p in rows_h.preorder if p]:
        pool = [p for p in rows_h.preorder if p]
        seq = rng.sample(pool, min(len(pool), rng.randint(1, 6)))
        if kind == "drillup" or rng.random() < 0.5:
            seq.sort(key=rows_h.preorder.index)
        listed = "{%s}" % ", ".join(member_text(rows_h, p) for p in seq)
        if kind == "drillup":
            if rng.random() < 0.5:
                at = rng.randint(1, len(rows_h.levels))
                members = [p for p in seq if len(p) <= at] if any(len(p) == at for p in seq) else list(seq)
                text = "DrillupLevel(%s, [%s].[%s].[%s])" % (listed, rows_h.dim, rows_h.name,
                                                             rows_h.levels[at - 1].name)
            else:
                lowest = max(len(p) for p in seq)
                members = [p for p in seq if len(p) <= lowest - 1]
                text = "DrillupLevel(%s)" % listed
        else:
            chosen = rng.sample(seq, min(len(seq), rng.randint(1, 2)))
            members = []
            i = 0
            while i < len(seq):
                p = seq[i]
                members.append(p)
                i += 1
                if p not in chosen:
                    continue
                if (kind == "drillupmember" or (i < len(seq) and is_under(p, seq[i]))):
                    while i < len(seq) and is_under(p, seq[i]):
                        i += 1
                else:
                    members.extend(rows_h.children[p])
            text = "%s(%s, {%s})" % ("DrillupMember" if kind == "drillupmember" else "ToggleDrillState", listed,
                                     ", ".join(member_text(rows_h, p) for p in chosen))
    elif kind == "drillrecursive":
        pool = [p for p in rows_h.preorder if p and len(p) < len(rows_h.levels)]
        chosen = rng.sample(pool, min(len(pool), rng.randint(1, 4))) if pool else []
        top_k = rng.choice([None, 1, 2])
        m = rng.choice(["q", "n", "hi"])
        members = []

        def drilled(p):
            kids = list(rows_h.children[p])
            if top_k is not None:
                vals = {c: model.value(sliced({rows_h: c}), m) for c in kids}
                kids = by_value(kids, vals, True)[:top_k]
            for c in kids:
                members.append(c)
                if c in chosen:
                    drilled(c)
        for p in level_members:
            members.append(p)
            if p in chosen and rows_h.children[p]:
                drilled(p)
        targets = "{%s}" % ", ".join(member_text(rows_h, p) for p in chosen) if chosen else "{}"
        if top_k is None:
            text = "DrilldownMember(%s.Members, %s, RECURSIVE)" % (level_text, targets)
        else:
            text = "DrilldownMemberTop(%s.Members, %s, %d, [Measures].[%s], , RECURSIVE)" % (
                level_text, targets, top_k, m)
    elif kind == "exists" and others:
        oh = rng.choice([h for h in hs if h is not rows_h])
        candidates = [p for p in oh.preorder if p]
        q = rng.choice(candidates) if candidates else ()
        facts = rng.random() < 0.5 or oh.dim != rows_h.dim
        if facts:
            members = [p for p in level_members if model.rows_of({rows_h: p, oh: q})]
        else:
            rows = list(model.dims[oh.dim][2].values()) if oh.table else model.fact
            members = [p for p in level_members
                       if any(rows_h.path(r)[:len(p)] == p and oh.path(r)[:len(q)] == q for r in rows)]
        text = "Exists(%s.Members, {%s}%s)" % (level_text, member_text(oh, q), ", 'fact'" if facts else "")
    elif kind == "leaves":
        p = rng.choice(rows_h.preorder)
        members = [c for c in rows_h.preorder if not rows_h.children[c] and c[:len(p)] == p]
        text = "Leaves(%s)" % (member_text(rows_h, p) if p else head)
    elif kind == "lag":
        members = list(level_members)
        text = level_text + ".Members"
        k = rng.choice([1, 2, -1])
        withs.append("MEMBER [Measures].[prev] AS ([Measures].[q], %s.CurrentMember.Lag(%d))" % (head, k))
        measures = [m for m in measures if m != "q"] + ["q"]
        lag_shift = k
    elif second is None:
        text, members = level_text + ".Members", list(level_members)
    else:
        oh, od = second[0], second[2]
        members = list(level_members)
        text = "%s.Members * [%s].[%s].[%s].Members" % (level_text, oh.dim, oh.name, oh.levels[od - 1].name)
    tuples = [(m,) for m in members] if second is None else [(m, o) for m in members for o in second[1]]
    # A calculated member on the rows' hierarchy: an aggregate of two members.
    agg = None
    if rng.random() < 0.3 and len(level_members) >= 2 and second is None:
        agg = rng.sample(level_members, 2)
        withs.append("MEMBER %s.[both] AS Aggregate({%s, %s})" % (head, member_text(rows_h, agg[0]),
                                                                  member_text(rows_h, agg[1])))
        text = "{%s, %s.[both]}" % (text, head)
        tuples = tuples + [(("calc", "both"),)]
    stat = None
    spare = [h for h in hs if h not in row_hiers]
    if spare and rng.random() < 0.35:
        sh = rng.choice(spare)
        sd = rng.randint(1, len(sh.levels))
        fn = rng.choice(["Correlation", "Covariance", "CovarianceN", "LinRegIntercept", "LinRegSlope", "LinRegR2",
                         "LinRegVariance", "LinRegPoint", "DistinctCount"])
        y, x = rng.choice(["q", "n", "hi"]), rng.choice(["q", "n", "hi"])
        over = "[%s].[%s].[%s].Members" % (sh.dim, sh.name, sh.levels[sd - 1].name)
        if fn == "DistinctCount":
            formula = "DistinctCount(%s * {[Measures].[%s]})" % (over, y)
        elif fn == "LinRegPoint":
            formula = "LinRegPoint(3, %s, [Measures].[%s], [Measures].[%s])" % (over, y, x)
        else:
            formula = "%s(%s, [Measures].[%s], [Measures].[%s])" % (fn, over, y, x)
        withs.append("MEMBER [Measures].[st] AS %s" % formula)
        stat = (fn, sh, list(sh.levels_order[sd]), y, x)
    non_empty = rng.random() < 0.5
    columns = (["[Measures].[%s]" % m for m in measures] + (["[Measures].[calc]"] if calc else []) +
               (["[Measures].[prev]"] if kind == "lag" else []) + (["[Measures].[st]"] if stat else []))
    mdx = "%sSELECT {%s} ON 0, %s%s ON 1 FROM m%s" % (
        "WITH " + " ".join(withs) + " " if withs else "", ", ".join(columns),
        "NON EMPTY " if non_empty else "", text, slicer_text)

    def cell(t, measure):
        ctx = {}
        if slicer:
            ctx[slicer[0]] = slicer[1]
        for h, m in zip(row_hiers, t):
            ctx[h] = ("agg", agg) if m == ("calc", "both") else m
        if measure == "prev":
            m = t[0]
            if m == ("calc", "both"):
                return None
            level = rows_h.levels_order[len(m)]
            at = level.index(m) - lag_shift
            if at < 0 or at >= len(level):
                return None
            ctx[rows_h] = level[at]
            return model.value(ctx, "q")
        if measure == "calc":
            a, b = model.value(ctx, calc[0]), model.value(ctx, calc[1])
            if a is None and b is None:
                return None
            return (a or 0) - (b or 0)
        if measure == "st":
            fn, sh, over, y, x = stat
            values = []
            for member in over:
                here = dict(ctx)
                here[sh] = member
                values.append((model.value(here, x), model.value(here, y)))
            if fn == "DistinctCount":
                return len([v for _, v in values if v is not None])
            return regression(fn, [(float(a), float(b)) for a, b in values if a is not None and b is not None], 3)
        return model.value(ctx, measure)

    names = (measures + (["calc"] if calc else []) + (["prev"] if kind == "lag" else []) +
             (["st"] if stat else []))
    want = []
    for t in tuples:
        cells = [cell(t, m) for m in names]
        if non_empty and all(c is None for c in cells):
            continue
        want.append((t, cells))
    # Headers: each row hierarchy's levels down to the deepest member shown.
    out = []
    widths = []
    for j, h in enumerate(row_hiers):
        deepest = max([1] + [len(t[j]) if t[j] != ("calc", "both") else 1 for t, _ in want])
        widths.append(deepest)
    columns_values = []
    for t, cells in want:
        header = []
        for j, h in enumerate(row_hiers):
            m = t[j]
            for level in range(1, widths[j] + 1):
                if m == ("calc", "both"):
                    header.append("both" if level == 1 else None)
                elif len(m) >= level:
                    header.append(h.caption[m[:level]])
                else:
                    header.append(None)
        columns_values.append(header)
        out.append((header, cells))
    # A header column of mixed types reads as text.
    if out:
        for c in range(len(out[0][0])):
            kinds = set(type(h[c]) for h, _ in out if h[c] is not None)
            if len(kinds) > 1:
                for h, _ in out:
                    if h[c] is not None:
                        h[c] = str(h[c])
    return mdx, [tuple(h) + tuple(c) for h, c in out]


def random_subselect(model, rng):
    """A query FROM a subselect that keeps some members of one
    hierarchy: the facts outside them are gone from every cell, totals
    included, and so are the members of that dimension outside them."""
    hs = rng.choice(model.hiers)
    depth = rng.randint(1, len(hs.levels))
    cands = hs.levels_order[depth] + ([p for p in hs.preorder if p] if rng.random() < 0.3 else [])
    if not cands:
        return None
    paths = rng.sample(cands, rng.randint(1, min(3, len(cands))))
    ho = rng.choice(model.hiers)
    od = rng.randint(1, len(ho.levels))
    measures = rng.sample(["rev", "q", "n", "hi"], rng.randint(1, 2))
    shown = ho
    if ho.dim == hs.dim:
        source = model.dims[ho.dim][2].values() if ho.table else model.fact
        kept = [r for r in source if any(hs.path(r)[:len(x)] == x for x in paths)]
        shown = Hier(ho.dim, ho.name, ho.levels, ho.table, ho.default)
        shown.build(kept)
    level_text = "[%s].[%s].[%s]" % (ho.dim, ho.name, ho.levels[od - 1].name)
    inner = "{%s}" % ", ".join(member_text(hs, p) for p in paths)
    mdx = ("SELECT {%s} ON 0, %s.Members ON 1 FROM (SELECT %s ON 0 FROM m)"
           % (", ".join("[Measures].[%s]" % x for x in measures), level_text, inner))
    out = []
    for p in shown.levels_order[od] if od < len(shown.levels_order) else []:
        header = [shown.caption[p[:level]] for level in range(1, od + 1)]
        out.append((header, [model.value({ho: p, "space": (hs, paths)}, x) for x in measures]))
    if out:
        for c in range(len(out[0][0])):
            kinds = set(type(h[c]) for h, _ in out if h[c] is not None)
            if len(kinds) > 1:
                for h, _ in out:
                    if h[c] is not None:
                        h[c] = str(h[c])
    return mdx, [tuple(h) + tuple(c) for h, c in out]


def sorted_rows(rows):
    def key(v):
        if v is None:
            return (2, 0, "")
        if isinstance(v, (int, float, D)) and not isinstance(v, bool):
            return (0, float(v), "")
        return (1, 0, str(v))
    return sorted((tuple(r) for r in rows), key=lambda r: [key(v) for v in r])


def random_drill(model, rng):
    """A DRILLTHROUGH of one random cell, the fact rows the model expects
    and the most rows it may return."""
    ctx, axis, parts = {}, None, []
    for h in rng.sample(model.hiers, rng.randint(0, 3)):
        candidates = [p for p in h.preorder if p]
        if not candidates:
            continue
        if rng.random() < 0.25 and len(candidates) > 1:
            ps = rng.sample(candidates, 2)
            ctx[h] = ("agg", ps)
            parts.append("{%s}" % ", ".join(member_text(h, p) for p in ps))
        else:
            p = rng.choice(candidates)
            ctx[h] = p
            if axis is None and rng.random() < 0.5:
                axis = "{%s}" % member_text(h, p)
            else:
                parts.append("{%s}" % member_text(h, p))
    columns, names = [], []
    arguments = {"rev": "amt", "q": "qty", "n": None, "lo": "amt", "hi": "qty", "avgq": "qty"}
    if rng.random() < 0.8:
        for _ in range(rng.randint(1, 4)):
            if rng.random() < 0.4:
                m = rng.choice(sorted(arguments))
                names.append("[Measures].[%s]" % m)
                columns.append(lambda f, m=m: 1 if arguments[m] is None else f[arguments[m]])
            else:
                h = rng.choice(model.hiers)
                d = rng.randint(1, len(h.levels))
                lv = h.levels[d - 1]
                key = rng.random() < 0.3
                text = "[%s].[%s].[%s]" % (h.dim, h.name, lv.name)
                names.append("Key(%s)" % text if key else text)

                def level(f, h=h, lv=lv, key=key):
                    row = model.row_of(h, f)
                    if row is None:
                        return None
                    return lv.caption(row) if lv.caption and not key else lv.key(row)
                columns.append(level)
    else:
        columns = [lambda f, c=c: f[c] for c in ("gid", "pid", "did", "chan", "amt", "qty")]
    limit = rng.choice([None, None, None, 0, 1, 3])
    mdx = "DRILLTHROUGH %sSELECT %sFROM m%s%s" % (
        "MAXROWS %d " % limit if limit is not None else "",
        "%s ON 0 " % axis if axis else "",
        " WHERE %s" % " * ".join(parts) if parts else "",
        " RETURN %s" % ", ".join(names) if names else "")
    want = [tuple(c(f) for c in columns) for f in model.rows_of(ctx)]
    return mdx, want, limit or None


def random_runs(dsadb, seed, count):
    rng = random.Random(seed)
    done = 0
    while done < count:
        model = Model(rng)
        db = dsadb.connect()
        for statement in model.sql():
            db.execute(statement)
        # NON EMPTY crossjoins read their facts first, from any size, or never.
        db.execute("SET mdx_crossjoin_pruning = %d" % rng.choice([0, 1, 1024]))
        # Cells grouped by the dimensions' keys, from any size, or never.
        db.execute("SET mdx_key_grouping = %d" % rng.choice([0, 1, 1, 10000]))
        for i in range(12):
            if i == 6 and model.fact:
                model.more_facts(db)
            mdx, want = random_query(model, rng)
            try:
                got = db.execute(mdx)
            except Exception as e:
                raise AssertionError((mdx, str(e)))
            same_rows(got, want, mdx)
            done += 1
        # Ytd and Mtd find their levels by TYPE, in the hierarchy's order.
        hd = [h for h in model.hiers if h.dim == "day"][0]
        want = []
        for p in hd.levels_order[2]:
            sibs = hd.children[p[:1]]
            vals = [v for v in (model.value({hd: x}, "q") for x in sibs[:sibs.index(p) + 1]) if v is not None]
            want.append((hd.caption[p[:1]], hd.caption[p], sum(vals) if vals else None, model.value({hd: p}, "q")))
        mdx = ("WITH MEMBER [Measures].[ytd] AS Sum(Ytd(), [Measures].[q]) MEMBER [Measures].[mtd] AS "
               "Sum(Mtd([day].CurrentMember), [Measures].[q]) SELECT {[Measures].[ytd], [Measures].[mtd]} ON 0, "
               "[day].[month].Members ON 1 FROM m")
        same_rows(db.execute(mdx), want, mdx)
        for _ in range(3):
            sub = random_subselect(model, rng)
            if sub is None:
                continue
            mdx, want = sub
            try:
                got = db.execute(mdx)
            except Exception as e:
                raise AssertionError((mdx, str(e)))
            same_rows(got, want, mdx)
        for _ in range(4):
            mdx, want, limit = random_drill(model, rng)
            try:
                got = db.execute(mdx)
            except Exception as e:
                raise AssertionError((mdx, str(e)))
            if limit is None:
                same_rows(sorted_rows(got), sorted_rows(want), mdx)
            else:
                check(len(got) == min(limit, len(want)), (mdx, len(got), len(want)))
                pool = sorted_rows(want)
                for row in got:
                    hit = [w for w in pool if len(w) == len(row) and all(near(a, b) for a, b in zip(row, w))]
                    check(hit, (mdx, row, "not a row of the cell"))
                    pool.remove(hit[0])
        db.close()


def aggregates(dsadb):
    """AGGREGATE: incremental views the cells are read from when one holds
    them, with the facts' answers."""
    db = dsadb.connect()
    q = db.execute
    for statement in ("CREATE TABLE shops (id INTEGER PRIMARY KEY, region TEXT, city TEXT)",
                      "CREATE TABLE sales (id INTEGER PRIMARY KEY, shop INTEGER, day DATE, amount DECIMAL(10,2), "
                      "qty INTEGER)",
                      "INSERT INTO shops VALUES (1, 'north', 'oslo'), (2, 'north', 'bergen'), (3, 'south', 'rome')",
                      "INSERT INTO sales VALUES (1, 1, DATE '2024-01-05', 10.00, 1), (2, 2, DATE '2024-02-07', 20.00, "
                      "2), (3, 3, DATE '2025-03-01', 30.00, 3), (4, 3, DATE '2025-03-02', 5.50, 1), "
                      "(5, 9, DATE '2025-04-01', 100.00, 7)"):
        q(statement)
    body = ("DIMENSION place FROM shops KEY shop REFERENCES id LEVELS (region, city), "
            "DIMENSION time LEVELS (EXTRACT(YEAR FROM day) AS year, EXTRACT(MONTH FROM day) AS month), "
            "MEASURE revenue AS SUM(amount), MEASURE units AS SUM(qty), MEASURE orders AS COUNT(*), "
            "MEASURE top AS MAX(amount), MEASURE low AS MIN(qty), MEASURE mean AS AVG(amount)")
    q("CREATE CUBE plain ON sales (%s)" % body)
    q("CREATE CUBE shop ON sales (%s, AGGREGATE by_region (place.region, time.year), "
      "AGGREGATE by_city (place.place.city), AGGREGATE by_month (time.month))" % body)
    check(q("SELECT count(*) FROM \"shop$by_region\"") == [(2,)], "the aggregate's rows")
    queries = [
        ("{[Measures].[revenue], [Measures].[orders], [Measures].[top]} ON 0, [place].[region].Members ON 1",
         "by_region"),
        ("{[Measures].[revenue], [Measures].[units], [Measures].[low]} ON 0, [time].[year].Members ON 1", "by_month"),
        ("{[Measures].[revenue]} ON 0, [place].[city].Members ON 1", "by_city"),
        ("{[Measures].[revenue]} ON 0, [place].[region].Members ON 1 WHERE [time].[2025]", "by_region"),
        ("{[Measures].[orders]} ON 0, [time].[month].Members ON 1", "by_month"),
        ("{[Measures].[orders]} ON 0 WHERE [place].[north]", "by_region"),
        # The facts without a shop: by_month joins no table, by_region would drop them.
        ("{[Measures].[orders]} ON 0", "by_month"),
        # Not held: AVG, levels below every aggregate's.
        ("{[Measures].[mean]} ON 0, [place].[region].Members ON 1", None),
        ("{[Measures].[revenue]} ON 0, [place].[city].Members ON 1 WHERE [time].[2025]", None),
        ("{[Measures].[orders]} ON 0, [time].[month].Members ON 1 WHERE [place].[north].[oslo]", None),
    ]

    def mdx(axes, cube):
        text = axes.split(" WHERE ")
        return "SELECT %s FROM %s%s" % (text[0], cube, " WHERE " + text[1] if len(text) > 1 else "")

    def compare(what, read=None):
        for axes, aggregate in queries:
            same_rows((read or q)(mdx(axes, "shop")), q(mdx(axes, "plain")), "%s: %s" % (what, axes))

    def reads(axes):
        plan = "\n".join(r[0] for r in q("EXPLAIN " + mdx(axes, "shop")))
        for name in ("by_region", "by_city", "by_month"):
            if '"shop$%s"' % name in plan:
                return name
        return None

    for axes, aggregate in queries:
        check(reads(axes) == aggregate, (axes, reads(axes), aggregate))
    compare("made")
    # Kept by each change, of the facts and of the dimension.
    q("INSERT INTO sales VALUES (6, 1, DATE '2025-01-01', 1.00, 4), (7, 2, DATE '2024-02-09', NULL, 0)")
    q("UPDATE sales SET amount = amount * 2 WHERE id IN (1, 3)")
    q("DELETE FROM sales WHERE id = 4")
    q("UPDATE shops SET region = 'east' WHERE id = 2")
    compare("after changes")
    # Kept at COMMIT: until then the cells read the facts.
    q("SET incremental_maintenance = commit")
    q("BEGIN")
    q("INSERT INTO sales VALUES (8, 3, DATE '2025-05-05', 50.00, 5)")
    check(reads(queries[0][0]) is None, "a change waits for COMMIT: the facts")
    compare("inside a transaction")
    q("COMMIT")
    q("SET incremental_maintenance = statement")
    check(reads(queries[0][0]) == "by_region", "read again after COMMIT")
    compare("after COMMIT")
    # A session that may read the tables but not the aggregates: the facts.
    q("CREATE ROLE viewer")
    q("GRANT SELECT ON sales TO viewer")
    q("GRANT SELECT ON shops TO viewer")
    q("SET SESSION AUTHORIZATION viewer")
    compare("without the aggregates' privileges")
    q("SET SESSION AUTHORIZATION DEFAULT")
    # The errors of an AGGREGATE clause.
    for clause, fragment in (("AGGREGATE a (nowhere.year)", "dimension"),
                             ("AGGREGATE a (time.century)", "level"),
                             ("AGGREGATE a (place.other.city)", "hierarchy"),
                             ("AGGREGATE a (time.year, time.month)", "twice"),
                             ("AGGREGATE a (time.year), AGGREGATE A (time.month)", "same name"),
                             ("AGGREGATE a time.year", "expected (")):
        raises(lambda: q("CREATE CUBE bad ON sales (%s, %s)" % (body, clause)), fragment)
    raises(lambda: q("CREATE CUBE bad ON sales (DIMENSION d LEVELS (qty), AGGREGATE a (d.qty), MEASURE m AS "
                     "COUNT(*))"), "after the measures")
    # A dump makes the cube and its aggregates again.
    text = db.dump()
    db2 = dsadb.connect()
    for statement in text.split(";\n"):
        statement = "\n".join(line for line in statement.split("\n") if not line.startswith("--"))
        if statement.strip():
            db2.execute(statement)
    compare("restored", db2.execute)
    check(db2.execute("EXPLAIN SELECT {[Measures].[orders]} ON 0, [time].[month].Members ON 1 FROM shop")[-1][0]
          .find('"shop$by_month"') >= 0, "restored aggregates are read")
    db2.close()
    # OR REPLACE makes them again (or none); DROP CUBE drops them.
    q("CREATE OR REPLACE CUBE shop ON sales (%s, AGGREGATE by_year (time.year))" % body)
    raises(lambda: q("SELECT * FROM \"shop$by_region\""), ("unknown", "table"))
    check(q("SELECT count(*) FROM \"shop$by_year\"") == [(2,)], "the new aggregate")
    q("CREATE OR REPLACE CUBE shop ON sales (%s)" % body)
    raises(lambda: q("SELECT * FROM \"shop$by_year\""), ("unknown", "table"))
    q("CREATE OR REPLACE CUBE shop ON sales (%s, AGGREGATE by_year (time.year))" % body)
    q("DROP CUBE shop")
    raises(lambda: q("SELECT * FROM \"shop$by_year\""), ("unknown", "table"))
    db.close()


def key_grouping(dsadb):
    """mdx_key_grouping: cells from the facts grouped by the dimensions'
    keys, mapped to members in memory, as the joins would answer them."""
    rng = random.Random(11)
    db = dsadb.connect()
    q = db.execute
    q("CREATE TABLE shops (id INTEGER PRIMARY KEY, region TEXT, city TEXT)")
    q("CREATE TABLE days (id INTEGER, y INTEGER, m INTEGER)")
    q("CREATE TABLE products (code TEXT PRIMARY KEY, cat TEXT)")
    q("INSERT INTO shops VALUES " + ", ".join("(%d, 'r%d', 'c%d')" % (i, i % 3, i) for i in range(1, 13)))
    q("INSERT INTO days VALUES " + ", ".join("(%d, %d, %d)" % (i, 2023 + i % 3, 1 + i % 12) for i in range(1, 31)))
    q("INSERT INTO products VALUES ('a', 'x'), ('b', 'x'), ('c', 'y')")
    q("CREATE TABLE sales (id INTEGER PRIMARY KEY, shop INTEGER, day INTEGER, product TEXT, amount DECIMAL(10,2), "
      "qty INTEGER)")
    rows = []
    for i in range(1, 401):
        shop = rng.choice(list(range(1, 13)) + [99, None])
        day = rng.choice(list(range(1, 31)) + [77, None])
        rows.append("(%d, %s, %s, '%s', %s, %d)" % (i, "NULL" if shop is None else shop, "NULL" if day is None else day,
                                                     rng.choice("abc"), "NULL" if rng.random() < 0.1 else
                                                     "%d.%02d" % (rng.randint(0, 99), rng.randint(0, 99)),
                                                     rng.randint(0, 9)))
    for at in range(0, len(rows), 100):
        q("INSERT INTO sales VALUES " + ", ".join(rows[at:at + 100]))
    q("CREATE CUBE k ON sales (DIMENSION place FROM shops KEY shop REFERENCES id LEVELS (region, city), "
      "DIMENSION time FROM days KEY day REFERENCES id LEVELS (y AS year, m AS month), "
      "DIMENSION product FROM products KEY product REFERENCES code LEVELS (cat, code), "
      "MEASURE revenue AS SUM(amount), MEASURE units AS SUM(qty), MEASURE orders AS COUNT(*), "
      "MEASURE top AS MAX(amount), MEASURE low AS MIN(qty), MEASURE mean AS AVG(amount))")
    cases = [
        ("SELECT {[Measures].[revenue], [Measures].[orders], [Measures].[top]} ON 0, [place].[region].Members ON 1 "
         "FROM k", True),
        ("SELECT {[Measures].[units], [Measures].[low]} ON 0, [place].[city].Members * [time].[year].Members ON 1 "
         "FROM k", True),
        ("SELECT [Measures].[revenue] ON 0, [place].[city].Members ON 1 FROM k WHERE [time].[2024]", True),
        ("SELECT [Measures].[orders] ON 0, [time].[month].Members ON 1 FROM k WHERE [place].[r1]", True),
        ("WITH MEMBER [place].[mix] AS Aggregate({[place].[r0].[c3], [place].[r2]}) SELECT [Measures].[revenue] ON 0, "
         "{[place].[mix], [place].[r1]} ON 1 FROM k", True),
        ("SELECT [Measures].[revenue] ON 0, [time].[year].Members ON 1 FROM (SELECT {[place].[r0], [place].[r2].[c5]} "
         "ON 0 FROM k)", True),
        ("SELECT NON EMPTY [place].[city].Members * [time].[month].Members ON 0 FROM k", True),
        ("SELECT [Measures].[orders] ON 0 FROM k", False),
        ("SELECT [Measures].[mean] ON 0, [place].[region].Members ON 1 FROM k", False),
        ("SELECT [Measures].[revenue] ON 0, [product].[cat].Members ON 1 FROM k", False),
    ]
    for text, keyed in cases:
        q("SET mdx_key_grouping = 0")
        want = q(text)
        q("SET mdx_key_grouping = 1")
        same_rows(q(text), want, text)
        plan = "\n".join(r[0] for r in q("EXPLAIN " + text))
        check(("cells by keys" in plan) == keyed, (text, plan))
    # Degenerate dimensions, their levels expressions over the facts' own
    # columns: grouped by those values, beside the keys.
    q("CREATE CUBE kd ON sales (DIMENSION place FROM shops KEY shop REFERENCES id LEVELS (region, city), "
      "DIMENSION goods LEVELS (product), "
      "DIMENSION size LEVELS (CASE WHEN qty >= 5 THEN 'big' ELSE 'small' END AS band, qty), "
      "MEASURE revenue AS SUM(amount), MEASURE orders AS COUNT(*), MEASURE top AS MAX(amount), "
      "MEASURE mean AS AVG(amount))")
    for text, keyed in [
            ("SELECT [Measures].[revenue] ON 0, [goods].[product].Members * [place].[region].Members ON 1 FROM kd",
             True),
            ("SELECT [Measures].[revenue] ON 0, [goods].[product].Members ON 1 FROM kd", False),
            ("SELECT {[Measures].[orders], [Measures].[top]} ON 0, [size].[band].Members * [place].[region].Members "
             "ON 1 FROM kd", True),
            ("SELECT [Measures].[revenue] ON 0, [size].[qty].Members ON 1 FROM kd WHERE ([goods].[a], [place].[r1])",
             True),
            ("WITH MEMBER [size].[mixed] AS Aggregate({[size].[big].[7], [size].[small]}) SELECT [Measures].[revenue] "
             "ON 0, {[size].[mixed], [size].[big]} * [place].[region].Members ON 1 FROM kd", True),
            ("SELECT [Measures].[revenue] ON 0, [place].[region].Members ON 1 FROM (SELECT {[size].[big]} ON 0 "
             "FROM kd)", True),
            ("SELECT NON EMPTY [goods].[product].Members * [size].[band].Members * [place].[city].Members ON 0 FROM kd",
             True),
            ("SELECT [Measures].[mean] ON 0, [size].[band].Members ON 1 FROM kd", False)]:
        q("SET mdx_key_grouping = 0")
        want = q(text)
        q("SET mdx_key_grouping = 1")
        same_rows(q(text), want, text)
        plan = "\n".join(r[0] for r in q("EXPLAIN " + text))
        check(("cells by keys" in plan) == keyed, (text, plan))
    # Keys a dimension repeats: the join counts its facts twice, so it reads them.
    q("INSERT INTO days VALUES (5, 2030, 1)")
    text = "SELECT [Measures].[orders] ON 0, [time].[year].Members ON 1 FROM k"
    q("SET mdx_key_grouping = 0")
    want = q(text)
    q("SET mdx_key_grouping = 1")
    same_rows(q(text), want, "a repeated key")
    check("cells by keys" not in "\n".join(r[0] for r in q("EXPLAIN " + text)), "a repeated key: the join")
    # From mdx_key_grouping facts, and with column mirrors on.
    q("SET mdx_key_grouping = 1000")
    check("cells by keys" not in "\n".join(r[0] for r in q("EXPLAIN " + cases[0][0])), "fewer facts: the join")
    q("SET mdx_key_grouping = 1")
    q("SET columnar_scans = off")
    check("cells by keys" not in "\n".join(r[0] for r in q("EXPLAIN " + cases[0][0])), "no mirrors: the join")
    db.close()


KEY_TYPES = ("INTEGER", "SMALLINT", "BIGINT", "DECIMAL(14,2)", "DOUBLE PRECISION")


def key_literal(value, kind):
    """A key as the column's type holds it: clamped to its range; a
    fraction only where the type has one."""
    limits = {"SMALLINT": 32767, "INTEGER": 2147483647, "BIGINT": 9223372036854775807, "DECIMAL(14,2)": 999999999999}
    if value is None:
        return "NULL"
    if isinstance(value, float):
        return repr(value) if kind in ("DECIMAL(14,2)", "DOUBLE PRECISION") else "NULL"
    top = limits.get(kind)
    if top is not None:
        value = max(-top - (kind != "DECIMAL(14,2)"), min(top, value))
    return str(value)


def key_types(dsadb):
    """Key grouping against the join, by key types: INTEGER, SMALLINT and
    BIGINT keys meet by value (signs, values past 2^31 and past a long,
    mixed widths); DECIMAL and DOUBLE keys, fractions among them, go to
    the join; NULL, unmatched and repeated keys; at the default threshold
    (10,000 facts, and one fewer) and with it at 1; rollups to a region,
    the All member, and a cube with an aggregate. The review's doubled
    total (BIGINT keys 1 and -1) is the first schema."""
    rng = random.Random(29)
    keys = [1, -1, 1000, -1000, 7, 2147483648, -2147483649, 9223372036854775807, -9223372036854775808]
    schemas = [("BIGINT", "BIGINT", [1], [1, -1], 10000)]
    for _ in range(18):
        schemas.append((rng.choice(KEY_TYPES), rng.choice(KEY_TYPES), rng.sample(keys, rng.randint(2, 6)),
                        rng.sample(keys, rng.randint(2, 6)) + [None, 5, 1.5], rng.choice([9999, 10000, 10001, 600])))
    for n, (dim_type, fact_type, dim_keys, fact_keys, facts) in enumerate(schemas):
        db = dsadb.connect()
        q = db.execute
        # A PRIMARY KEY on half the dimensions; the rest may repeat a key.
        q("CREATE TABLE d (id %s%s, region TEXT, city TEXT)" % (dim_type, " PRIMARY KEY" if n % 2 == 0 else ""))
        seen = set()
        rows = []
        for i, k in enumerate(dim_keys):
            literal = key_literal(k, dim_type)
            if literal in seen and n % 2 == 0:
                continue
            seen.add(literal)
            rows.append("(%s, 'r%d', 'c%d')" % (literal, i % 2, i))
        if n % 2 and n % 4 == 1:
            rows.append(rows[0])
        q("INSERT INTO d VALUES " + ", ".join(rows))
        q("CREATE TABLE f (k %s, qty INTEGER, amount DOUBLE PRECISION)" % fact_type)
        values = []
        for i in range(facts):
            literal = key_literal(rng.choice(fact_keys), fact_type)
            values.append("(%s, %d, %r)" % (literal, rng.randint(-3, 9), rng.randint(0, 400) / 8.0))
        for at in range(0, len(values), 100):
            q("INSERT INTO f VALUES " + ", ".join(values[at:at + 100]))
        body = ("DIMENSION place FROM d KEY k REFERENCES id LEVELS (region, city), MEASURE units AS SUM(qty), "
                "MEASURE orders AS COUNT(*), MEASURE money AS SUM(amount), MEASURE top AS MAX(qty)")
        q("CREATE CUBE c ON f (%s)" % body)
        q("CREATE CUBE a ON f (%s, AGGREGATE by_region (place.region))" % body)
        texts = ["SELECT {[Measures].[units], [Measures].[orders], [Measures].[money], [Measures].[top]} ON 0, "
                 "[place].[city].Members ON 1 FROM %s",
                 "SELECT {[Measures].[units], [Measures].[orders]} ON 0, [place].[region].Members ON 1 FROM %s",
                 "SELECT {[Measures].[units], [Measures].[money]} ON 0, {[place].[All]} ON 1 FROM %s"]
        for cube in ("c", "a"):
            for text in texts:
                text = text % cube
                q("SET mdx_key_grouping = 0")
                want = q(text)
                for setting in (10000, 1):
                    q("SET mdx_key_grouping = %d" % setting)
                    same_rows(q(text), want, (dim_type, fact_type, facts, setting, text))
        # Against SQL itself: the join's units by region.
        q("SET mdx_key_grouping = 1")
        got = {r[0]: r[1] for r in q("SELECT [Measures].[units] ON 0, [place].[region].Members ON 1 FROM c")}
        sql = {r[0]: r[1] for r in q("SELECT region, SUM(qty) FROM f JOIN d ON f.k = d.id GROUP BY region")}
        for region in got:
            check(got[region] == sql.get(region), ("units by the join", dim_type, fact_type, region, got, sql))
        db.close()


def wire(program):
    """MDX through the server's PostgreSQL protocol."""
    try:
        import psycopg
    except ImportError:
        print("mdx: psycopg is not installed; the protocol checks are skipped")
        return
    import socket
    import subprocess
    import time
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    sockets = tempfile.mkdtemp(prefix="dsadb-mdx-sock-")
    from postgres_fixture import endpoint
    server = subprocess.Popen([program, "--serve", "--port", str(port)] + endpoint(sockets),
                              stderr=subprocess.PIPE, text=True)
    try:
        deadline = time.time() + 10
        while True:
            try:
                socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
                break
            except OSError:
                if time.time() > deadline:
                    raise
                time.sleep(0.05)
        dsn = "host=127.0.0.1 port=%d user=tester dbname=db" % port
        con = psycopg.connect(dsn, autocommit=True)
        cur = con.cursor()
        for statement in SCHEMA.split(";\n"):
            if statement.strip():
                cur.execute(statement)
        text = ("SELECT {[Measures].[revenue], [Measures].[units]} ON COLUMNS, [time].[year].Members ON ROWS "
                "FROM [sales_cube]")
        for prepare in (False, True, True):
            cur.execute(text, prepare=prepare)
            check([d.name for d in cur.description] == ["time.year", "revenue", "units"], cur.description)
            check([d.type_code for d in cur.description] == [23, 1700, 20], cur.description)
            check(cur.fetchall() == [(2023, D("500.50"), 7), (2024, D("360.25"), 8)], "extended")
        simple = psycopg.ClientCursor(con)
        simple.execute(text)
        check(simple.fetchall() == [(2023, D("500.50"), 7), (2024, D("360.25"), 8)], "simple")
        # A statement described before it runs: its columns come from running it.
        pg = con.pgconn
        pg.prepare(b"mdx_statement", text.encode())
        described = pg.describe_prepared(b"mdx_statement")
        check(described.nfields == 3 and described.fname(1) == b"revenue", described.nfields)
        cur.execute("SET mdx_column_names = unique")
        cur.execute("SELECT {[time].[2023], [time].[2024]} * {[Measures].[units]} ON 0 FROM sales_cube")
        check([d.name for d in cur.description] == ["([time].[2023], [Measures].[units])",
                                                    "([time].[2024], [Measures].[units])"], cur.description)
        cur.execute("RESET mdx_column_names")
        cur.execute("SELECT {[time].[2023], [time].[2024]} * {[Measures].[units]} ON 0 FROM sales_cube")
        check([d.name for d in cur.description] == ["2023 / units", "2024 / units"], cur.description)
        cur.execute("SET language = mdx")
        cur.execute("SELECT FROM sales_cube WHERE [Measures].[orders]")
        check(cur.fetchall() == [(7,)], "mdx session")
        try:
            cur.execute("SELECT [time].[nope].Children ON 0 FROM sales_cube")
            check(False, "an error")
        except psycopg.Error as e:
            check(e.sqlstate == "42704" and e.diag.statement_position == "8", (e.sqlstate, e.diag.statement_position))
        cur.execute("SELECT [time].[2023].Children ON 0 FROM sales_cube")
        check([d.name for d in cur.description] == ["Q1", "Q2"], cur.description)
        # DRILLTHROUGH: the fact's columns, or RETURN's named as the rows' headers are.
        cur.execute("DRILLTHROUGH SELECT FROM sales_cube WHERE [time].[2023].[Q2]")
        check([d.name for d in cur.description] == ["date_id", "product_id", "channel", "amount", "qty"],
              cur.description)
        check(cur.fetchall() == [(3, 1, "store", D("120.00"), 1)], "drillthrough")
        cur.execute("DRILLTHROUGH SELECT FROM sales_cube WHERE [time].[2023].[Q2] RETURN [time].[month], "
                    "Key([time].[month]), [product].[brand].[brand], [Measures].[revenue]", prepare=True)
        check([d.name for d in cur.description] == ["time.month", "key(time.month)", "product.brand.brand",
                                                    "revenue"], cur.description)
        check(cur.fetchall() == [("Apr", 4, "Acme", D("120.00"))], "drillthrough returning")
        # A session's members are its own: another connection has none.
        cur.execute("CREATE SESSION MEMBER [sales_cube].[Measures].[twice] AS [Measures].[orders] * 2")
        check(cur.statusmessage == "CREATE MEMBER", cur.statusmessage)
        cur.execute("SELECT FROM sales_cube WHERE [Measures].[twice]")
        check(cur.fetchall() == [(14,)], "a session member")
        con2 = psycopg.connect(dsn, autocommit=True)
        cur2 = con2.cursor()
        try:
            cur2.execute("SELECT FROM [sales_cube] WHERE [Measures].[twice]")
            check(False, "another session's member")
        except psycopg.Error as e:
            check(e.sqlstate == "42704", e.sqlstate)
        con2.close()
        cur.execute("SELECT FROM sales_cube WHERE [Measures].[twice]")
        check(cur.fetchall() == [(14,)], "still the session's")
        con.close()
        con = psycopg.connect(dsn, autocommit=True)
        try:
            con.execute("SELECT FROM [sales_cube] WHERE [Measures].[twice]")
            check(False, "a member past its session")
        except psycopg.Error as e:
            check(e.sqlstate == "42704", e.sqlstate)
        con.close()
    finally:
        server.terminate()
        _, err = server.communicate(timeout=20)
        shutil.rmtree(sockets, ignore_errors=True)
        check(server.returncode == 0, err)
        check("ERROR: AddressSanitizer" not in err and "runtime error" not in err, err)


def main():
    dsadb = load(sys.argv[1])
    program = sys.argv[2] if len(sys.argv) > 2 else None
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 600
    fixed(dsadb)
    ddl(dsadb)
    aggregates(dsadb)
    key_grouping(dsadb)
    key_types(dsadb)
    if program:
        wire(program)
    random_runs(dsadb, seed, count)
    print("mdx checks passed: %d" % CHECKS[0])


if __name__ == "__main__":
    main()
