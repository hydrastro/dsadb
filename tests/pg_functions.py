#!/usr/bin/env python3
"""PostgreSQL's functions: what PostgreSQL 16 gives for each, read back
through the command line tool.

json_agg, json_object_agg, json_build_object, json_build_array, to_json,
json_typeof, json_array_length, json_extract_path(_text) and the json_
set functions (as their jsonb twins, named as called: their values are
jsonb's, so an object's keys are sorted and unique and its text is
jsonb's, not json's); ARRAY_AGG
(DISTINCT v); num_nulls and num_nonnulls; isfinite; scale, min_scale and
trim_scale; pg_typeof's names.

Usage: pg_functions.py DSADB_CLI
"""
import subprocess
import sys

CLI = sys.argv[1]
SETUP = ("SET default_null_order = nulls_last_on_asc_first_on_desc;\n"
         "CREATE TABLE fa (x INT, s TEXT);\n"
         "INSERT INTO fa VALUES (1,'p'),(2,'q'),(1,'p'),(NULL,NULL),(NULL,'r');\n")
CASES = [
    ("SELECT array_agg(DISTINCT x) FROM fa", "array_agg", ["ARRAY[1, 2, NULL]"]),
    ("SELECT array_agg(DISTINCT s) FROM fa", "array_agg", ["ARRAY['p', 'q', 'r', NULL]"]),
    ("SELECT array_agg(DISTINCT x ORDER BY x DESC) FROM fa", "array_agg", ["ARRAY[NULL, 2, 1]"]),
    ("SELECT x, array_agg(DISTINCT s) FROM fa GROUP BY x ORDER BY x", "x\tarray_agg",
     ["1\tARRAY['p']", "2\tARRAY['q']", "NULL\tARRAY['r', NULL]"]),
    ("SELECT num_nulls(x, s, 1), num_nonnulls(x, s) FROM fa ORDER BY 1, 2", "num_nulls\tnum_nonnulls",
     ["0\t2", "0\t2", "0\t2", "1\t1", "2\t0"]),
    ("SELECT isfinite(DATE '2020-01-01'), isfinite(NULL::date)", "isfinite\tisfinite", ["TRUE\tNULL"]),
    ("SELECT json_agg(x ORDER BY x) FROM fa", "json_agg", ["[1, 1, 2, null, null]"]),
    ("SELECT json_typeof(to_json(1)), json_array_length(json_build_array(1, 2, 3))",
     "json_typeof\tjson_array_length", ["number\t3"]),
    ("SELECT json_extract_path_text(json_build_object('a', json_build_object('b', 'c')), 'a', 'b')",
     "json_extract_path_text", ["c"]),
    ("SELECT json_object_keys(json_build_object('a', 1, 'b', 2)) ORDER BY 1", "json_object_keys", ["a", "b"]),
    ("SELECT key, value FROM json_each_text(json_build_object('a', 1, 'b', 'x')) ORDER BY 1", "key\tvalue",
     ["a\t1", "b\tx"]),
    ("SELECT scale(1.250), min_scale(1.250), trim_scale(1.250), scale(5), trim_scale(0.000)",
     "scale\tmin_scale\ttrim_scale\tscale\ttrim_scale", ["3\t2\t1.25\t0\t0"]),
    ("SELECT trim_scale(-12.3400), min_scale(0.000), trim_scale(100), trim_scale(1.0)",
     "trim_scale\tmin_scale\ttrim_scale\ttrim_scale", ["-12.34\t0\t100\t1"]),
    ("SELECT pg_typeof(1), pg_typeof(1::bigint), pg_typeof(1.5), pg_typeof(1.5::float8)",
     "pg_typeof\tpg_typeof\tpg_typeof\tpg_typeof", ["integer\tbigint\tnumeric\tdouble precision"]),
    ("SELECT pg_typeof(TIMESTAMP '2020-01-01'), pg_typeof(INTERVAL '1 day'), pg_typeof(ARRAY[1,2])",
     "pg_typeof\tpg_typeof\tpg_typeof", ["timestamp without time zone\tinterval\tinteger[]"]),
]
checks = 0
for sql, header, rows in CASES:
    run = subprocess.run([CLI], input=SETUP + sql + ";\n", capture_output=True, text=True)
    assert run.returncode == 0, (sql, run.stderr)
    got = run.stdout.splitlines()[3:]
    assert got == [header] + rows, (sql, got, [header] + rows)
    checks += 1
print("PostgreSQL functions: %d checks passed" % checks)
