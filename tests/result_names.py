#!/usr/bin/env python3
"""Result column names as PostgreSQL gives them, and repeated names.

An unnamed select item takes its name from its syntax, as PostgreSQL 16
names it (the names below are its own): a column by its name, a call by
its function's, CASE by its ELSE or else "case", a cast by what it casts
or else by the type's name, ARRAY, ROW and EXISTS by those words, and
anything else "?column?". A derived table may repeat a name, as in
PostgreSQL; a reference to a repeated name is ambiguous (42702), and so
is a USING or NATURAL column that one side repeats. Implicit names
count in ORDER BY, GROUP BY and DISTINCT ON, as in PostgreSQL.

Usage: result_names.py DSADB_CLI
"""
import subprocess
import sys

CLI = sys.argv[1]

NAMES = [
    ("a + 1", "?column?"), ("1", "?column?"), ("'x'", "?column?"), ("NULL", "?column?"),
    ("TRUE", "?column?"), ("-a", "?column?"), ("(a)", "a"), ("((a))", "a"), ("(a + 1)", "?column?"),
    ("a::text", "a"), ("a::text::integer", "a"), ("CAST(a AS BIGINT)", "a"),
    ("CAST(a + 1 AS BIGINT)", "int8"), ("'1'::integer", "int4"), ("'1'::int", "int4"),
    ("'1'::bigint", "int8"), ("'1'::smallint", "int2"), ("'1'::real", "float4"),
    ("'1'::double precision", "float8"), ("'1'::boolean", "bool"), ("'1'::numeric(10,2)", "numeric"),
    ("'1'::decimal", "numeric"), ("'x'::varchar(10)", "varchar"), ("'x'::character varying", "varchar"),
    ("'x'::char(3)", "bpchar"), ("'x'::text", "text"), ("'2020-01-01'::date", "date"),
    ("'2020-01-01'::timestamp with time zone", "timestamptz"), ("coalesce(a, 1)", "coalesce"),
    ("COALESCE(a, 1)", "coalesce"), ("nullif(a, 1)", "nullif"), ("greatest(a, 1)", "greatest"),
    ("least(a, 1)", "least"), ("upper(s)", "upper"), ("upper(s)::text", "upper"),
    ("lower(s) || 'y'", "?column?"), ("length(s)", "length"), ("extract(year from ts)", "extract"),
    ("current_date", "current_date"), ("CURRENT_TIMESTAMP", "current_timestamp"),
    ("current_user", "current_user"), ("user", "user"), ("count(*)", "count"), ("sum(a)", "sum"),
    ("avg(a)", "avg"), ("string_agg(s, ',')", "string_agg"), ("row_number() over ()", "row_number"),
    ("sum(a) over (partition by id)", "sum"), ("sum(a) filter (where a > 0)", "sum"),
    ("CASE WHEN a > 1 THEN 1 ELSE 0 END", "case"), ("CASE WHEN a > 1 THEN 1 END", "case"),
    ("CASE WHEN a > 1 THEN 1 ELSE id END", "id"), ("CASE a WHEN 1 THEN 'one' ELSE s END", "s"),
    ("CASE WHEN a > 1 THEN 1 ELSE a + 1 END", "case"),
    ("CASE WHEN a > 1 THEN 1 ELSE CASE WHEN a > 0 THEN 2 ELSE id END END", "id"),
    ("ARRAY[1,2]", "array"), ("arr[1]", "arr"), ("EXISTS (SELECT 1)", "exists"),
    ("(SELECT 1)", "?column?"), ("(SELECT a FROM t)", "a"), ("(SELECT a AS z FROM t)", "z"),
    ("(SELECT max(a) FROM t)", "max"), ("a IS NULL", "?column?"), ("a BETWEEN 1 AND 2", "?column?"),
    ("a IN (1, 2)", "?column?"), ("s LIKE 'x%'", "?column?"), ("t.a", "a"), ("t.id + t.a", "?column?"),
    ("substring(s from 1 for 1)", "substring"), ("position('x' in s)", "position"), ("trim(s)", "btrim"),
    ("trim(leading 'x' from s)", "ltrim"), ("trim(trailing 'x' from s)", "rtrim"),
    ("ts AT TIME ZONE 'UTC'", "timezone"), ("s COLLATE \"C\"", "s"), ("localtimestamp", "localtimestamp"),
    ("pg_catalog.upper(s)", "upper"), ("mod(a, 2)", "mod"), ("a % 2", "?column?"), ('"a"', "a"),
    ("a AS \"Weird Name\"", "Weird Name"),
]

SETUP = ("CREATE TABLE t (id INTEGER, a INTEGER, s TEXT, arr INTEGER[], ts TIMESTAMP);\n"
         "INSERT INTO t VALUES (1, 2, 'x', ARRAY[1,2], TIMESTAMP '2020-01-01 00:00:00');\n")

# Derived tables: (query, header, rows) or (query, SQLSTATE).
DERIVED = [
    ("SELECT * FROM (SELECT 1, 2) x", "?column?\t?column?", ["1\t2"]),
    ("SELECT * FROM (SELECT 1, 2) AS x(a, a)", "a\ta", ["1\t2"]),
    ("WITH w(a, a) AS (SELECT 1, 2) SELECT * FROM w", "a\ta", ["1\t2"]),
    ("WITH w AS (SELECT 1 AS a, 2 AS a) SELECT * FROM w", "a\ta", ["1\t2"]),
    ("SELECT x.* FROM (SELECT 1 AS a, 2 AS a) x", "a\ta", ["1\t2"]),
    ("SELECT * FROM (SELECT 1 AS a, 2 AS a UNION ALL SELECT 3, 4) x ORDER BY 1", "a\ta", ["1\t2", "3\t4"]),
    ("SELECT * FROM (SELECT 1 AS a, 2 AS a) x NATURAL JOIN (SELECT 1 AS b) y", "a\ta\tb", ["1\t2\t1"]),
    ("SELECT count(*) FROM (SELECT 1 AS a, 2 AS a) x", "count", ["1"]),
    ("WITH w AS (SELECT 1 AS a, 2 AS a) SELECT a FROM w", "42702"),
    ("SELECT x.a FROM (SELECT 1 AS a, 2 AS a) x", "42702"),
    ("SELECT * FROM (SELECT 1 AS a, 2 AS a) x JOIN (SELECT 1 AS a) y USING (a)", "42702"),
    ("SELECT * FROM (SELECT 1 AS a) x JOIN (SELECT 1 AS a, 2 AS a) y USING (a)", "42702"),
    ("SELECT * FROM (SELECT 1 AS a, 2 AS a) x NATURAL JOIN (SELECT 1 AS a) y", "42702"),
    ("SELECT a + 1 AS v, a + 1 AS v FROM t ORDER BY v", "v\tv", ["3\t3"]),
    ("SELECT a AS v, id AS v FROM t ORDER BY v", "42702"),
    ("CREATE TABLE c AS SELECT 1, 2", "42701"),
    # Implicit names count in ORDER BY, GROUP BY and DISTINCT ON.
    ("SELECT upper(s) FROM t ORDER BY upper", "upper", ["X"]),
    ("SELECT count(*) FROM t ORDER BY count", "count", ["1"]),
    ("SELECT a + 1 FROM t ORDER BY \"?column?\"", "?column?", ["3"]),
    ("SELECT upper(s) FROM t GROUP BY upper", "upper", ["X"]),
    ("SELECT sum(a) FROM t GROUP BY id ORDER BY sum", "sum", ["2"]),
    ("SELECT DISTINCT upper(s) FROM t ORDER BY upper", "upper", ["X"]),
    ("SELECT DISTINCT ON (upper) upper(s) FROM t", "upper", ["X"]),
    ("SELECT CASE WHEN a > 0 THEN 1 ELSE id END FROM t ORDER BY id", "id", ["1"]),
    ("SELECT id, CASE WHEN a > 0 THEN 1 ELSE id END FROM t ORDER BY id", "42702"),
    ("SELECT id, CASE WHEN a > 0 THEN 1 ELSE id END FROM t ORDER BY id + 0", "id\tid", ["1\t1"]),
]


def run(script):
    done = subprocess.run([CLI], input=script, capture_output=True, text=True)
    return done.returncode, done.stdout, done.stderr


checks = 0
script = SETUP + "".join("SELECT %s FROM t;\n" % item for item, _ in NAMES)
code, out, err = run(script)
assert code == 0, err
lines = out.splitlines()[2:]
assert len(lines) == 2 * len(NAMES), (len(lines), err)
for i, (item, name) in enumerate(NAMES):
    assert lines[2 * i] == name, (item, lines[2 * i], name)
    checks += 1

for case in DERIVED:
    code, out, err = run(SETUP + case[0] + ";\n")
    lines = out.splitlines()[2:]
    if len(case) == 2:
        assert code != 0 and case[1] in err, (case, out, err)
    else:
        assert code == 0 and lines == [case[1]] + case[2], (case, lines, err)
    checks += 1

print("result names: %d checks passed" % checks)
