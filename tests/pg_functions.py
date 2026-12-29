#!/usr/bin/env python3
"""PostgreSQL's functions: what PostgreSQL 16 gives for each, read back
through the command line tool.

json_agg, json_object_agg, json_build_object, json_build_array, to_json,
json_typeof, json_array_length, json_extract_path(_text) and the json_
set functions (as their jsonb twins, named as called: their values are
jsonb's, so an object's keys are sorted and unique and its text is
jsonb's, not json's); ARRAY_AGG
(DISTINCT v); num_nulls and num_nonnulls; isfinite; scale, min_scale and
trim_scale; pg_typeof's names; format() and its errors; quote_ident,
quote_literal and quote_nullable; ARRAY[1, '2']. Then
information_schema._pg_expandarray: its forms, its errors and the
metadata queries the JDBC driver sends (getPrimaryKeys, getIndexInfo
whole, with its ASC_OR_DESC, and getBestRowIdentifier) over a table's
keys and indexes; and pg_index's int2vector columns (indkey, indoption)
subscripted from 0, through a derived table too, while a name's
subscript stays its character.

Usage: pg_functions.py DSADB_CLI
"""
import subprocess
import sys

CLI = sys.argv[1]
SETUP = ("SET default_null_order = nulls_last_on_asc_first_on_desc;\n"
         "CREATE TABLE fa (x INT, s TEXT);\n"
         "INSERT INTO fa VALUES (1,'p'),(2,'q'),(1,'p'),(NULL,NULL),(NULL,'r');\n")
CASES = [
    ("SELECT 'public' OPERATOR(pg_catalog.~~) ('p_b%'), 'ABC' ~~* 'ab%', "
     "'a' !~~ 'A', 'a' OPERATOR(pg_catalog.!~~*) 'A', 'a_b' ~~ 'a!_b' ESCAPE '!', NULL::text ~~ '%'",
     "\t".join(["?column?"] * 6), ["TRUE\tTRUE\tTRUE\tFALSE\tTRUE\tNULL"]),
    ("SELECT 'abc' ~ '^a', 'ABC' ~* '^a', 'abc' !~ '^a', 'ABC' !~* '^a', ~~12",
     "\t".join(["?column?"] * 5), ["TRUE\tTRUE\tFALSE\tFALSE\t12"]),
    ("SELECT array_agg(DISTINCT x) FROM fa", "array_agg", ["ARRAY[1, 2, NULL]"]),
    ("SELECT array_agg(DISTINCT s) FROM fa", "array_agg", ["ARRAY['p', 'q', 'r', NULL]"]),
    ("SELECT array_agg(DISTINCT x ORDER BY x DESC) FROM fa", "array_agg", ["ARRAY[NULL, 2, 1]"]),
    # A quoted string beside typed elements takes their type, as PostgreSQL reads ARRAY[1, '2'].
    ("SELECT ARRAY[1, '2', NULL], ARRAY[DATE '2024-01-01', '2024-02-01']", "array\tarray",
     ["ARRAY[1, 2, NULL]\tARRAY[DATE '2024-01-01', DATE '2024-02-01']"]),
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
    ("SELECT pg_typeof(now()), pg_typeof(CURRENT_TIME), pg_typeof(LOCALTIMESTAMP)",
     "pg_typeof\tpg_typeof\tpg_typeof",
     ["timestamp with time zone\ttime with time zone\ttimestamp without time zone"]),
    # format(): %s, %I, %L, %%, positions, flags and widths, as PostgreSQL 16 gives them.
    ("SELECT format('Hello %s, %I and %L', 'world', 'My Table', 'it''s')", "format",
     ["Hello world, \"My Table\" and 'it''s'"]),
    ("SELECT format('%1$s-%1$s %2$s', 'a', 'b'), format('[%10s][%-5s]', 'x', 'y'), format('%%')",
     "format\tformat\tformat", ["a-a b\t[         x][y    ]\t%"]),
    ("SELECT format('%s %s %s', 1, 2.50, true), format('%s|%s', NULL, 'x'), format('%L|%L', NULL, 42)",
     "format\tformat\tformat", ["1 2.50 t\t|x\tNULL|'42'"]),
    ("SELECT format('%I.%I', 'public', 'select'), format('%I', 'Abc'), format('%I', 'a\"b'), format('%I', 'name')",
     "format\tformat\tformat\tformat", ["public.\"select\"\t\"Abc\"\t\"a\"\"b\"\tname"]),
    ("SELECT format('%L', 'a\\b'), format('%*s|', 6, 'ab'), format('%-*s|', 6, 'ab'), format('%1$*2$s|', 'ab', 5)",
     "format\tformat\tformat\tformat", ["E'a\\\\\\\\b'\t    ab|\tab    |\t   ab|"]),  # the CLI doubles a \
    ("SELECT format('%3$s %1$s %s', 'a', 'b', 'c'), format('%3s|', 'äö'), format(NULL) IS NULL",
     "format\tformat\t?column?", ["c a b\t äö|\tTRUE"]),
    ("SELECT quote_ident('select'), quote_literal('it''s'), quote_literal(NULL) IS NULL, quote_nullable(NULL)",
     "quote_ident\tquote_literal\t?column?\tquote_nullable", ["\"select\"\t'it''s'\tTRUE\tNULL"]),
    # Aggregates of collected values as window functions, as PostgreSQL 16 gives them.
    ("SELECT x, string_agg(s, ',') OVER (ORDER BY x) FROM fa ORDER BY x, s", "x\tstring_agg",
     ["1\tp,p", "1\tp,p", "2\tp,p,q", "NULL\tp,p,q,r", "NULL\tp,p,q,r"]),
    ("SELECT x, array_agg(x) OVER (ORDER BY x ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM fa ORDER BY x",
     "x\tarray_agg", ["1\tARRAY[1]", "1\tARRAY[1, 1]", "2\tARRAY[1, 2]", "NULL\tARRAY[2, NULL]",
                      "NULL\tARRAY[NULL, NULL]"]),
    ("SELECT DISTINCT s, jsonb_agg(x) FILTER (WHERE x IS NOT NULL) OVER (PARTITION BY s) FROM fa ORDER BY s",
     "s\tjsonb_agg", ["p\t[1, 1]", "q\t[2]", "r\tNULL", "NULL\tNULL"]),
    # to_char of intervals: PostgreSQL's fields, each with the value's sign.
    ("SELECT to_char(INTERVAL '1-2' YEAR TO MONTH, 'YYYY MM DDD Q'), "
     "to_char(INTERVAL '3 04:05:06.789' DAY TO SECOND, 'DD HH24:MI:SS.MS SSSS AM')",
     "to_char\tto_char", ["0001 02 420 1\t03 04:05:06.789 14706 AM"]),
    ("SELECT to_char(INTERVAL '-90' MINUTE, 'HH24:MI FMHH24th'), "
     "to_char(-(INTERVAL '3 04:05:06' DAY TO SECOND), 'DD \"d\" HH12 WW')",
     "to_char\tto_char", ["-01:-30 -1st\t-3 d -04 01"]),
]
# Arrays as text: PostgreSQL's array text, from a cast, format and concat;
# arrays of jsonb.
CASES += [
    ("SELECT CAST(ARRAY[1,2,3] AS TEXT), ARRAY['a b', 'c\"d', NULL]::text, ARRAY[1.5, 2]::text",
     "array\tarray\tarray", ['{1,2,3}\t{"a b","c\\\\"d",NULL}\t{1.5,2}']),
    ("SELECT ARRAY['null', 'NULL', '']::text, ARRAY[true,false]::text, ARRAY[]::int[]::text, ARRAY[1,2]::varchar(3)",
     "array\tarray\tarray\tarray", ['{"null","NULL",""}\t{t,f}\t{}\t{1,']),
    ("SELECT format('%s|%L', ARRAY[1,2], ARRAY['a']), concat('a', ARRAY[1], 'b'), concat_ws('-', ARRAY['x y'], 3)",
     "format\tconcat\tconcat_ws", ["{1,2}|'{a}'\ta{1}b\t{\"x y\"}-3"]),
    ("SELECT ARRAY['{\"a\":1}'::jsonb, NULL]::text, (ARRAY['{\"a\":1}'::jsonb])[1] -> 'a'",
     "array\t?column?", ['{"{\\\\"a\\\\": 1}",NULL}\t1']),
    ("SELECT ARRAY[E'\\\\x01'::bytea]::text, ARRAY[DATE '2024-01-02', NULL]::text",
     "array\tarray", ['{"\\\\\\\\x01"}\t{2024-01-02,NULL}']),
]
# boolean_text: SQL's TRUE and FALSE, or PostgreSQL's true, false, t and f.
MODEL_CASES = [
    ("postgresql", "SELECT true::text, false || 'x', concat(true, 1), CAST(false AS VARCHAR(3)), format('%s', true)",
     "text\t?column?\tconcat\tvarchar\tformat", ["true\tfalsex\tt1\tfal\tt"]),
    ("standard", "SELECT true::text, concat(true, 1)", "text\tconcat", ["TRUE\tTRUE1"]),
]
ERRORS = [("SELECT format('%s')", "22023"), ("SELECT format('%x', 1)", "22023"), ("SELECT format('%')", "22023"),
          ("SELECT to_char(INTERVAL '1' DAY, 'Mon')", "22007"), ("SELECT to_char(INTERVAL '1' DAY, 'D')", "22007"),
          ("SELECT string_agg(s, ',' ORDER BY s) OVER () FROM fa", "0A000"),
          ("SELECT array_agg(DISTINCT x) OVER () FROM fa", "0A000"),
          ("SELECT format('%0$s', 1)", "22023"), ("SELECT format('%I', NULL)", "22004"),
          ("SELECT format('%*2$s|%s', 'ab', 5)", "22023")]
EXPAND_SETUP = SETUP + ("CREATE TABLE ea (b INT, a INT, c TEXT, PRIMARY KEY (a, b));\n"
                        "CREATE INDEX ea_c ON ea (c, b);\n"
                        "CREATE INDEX ea_h ON ea USING HASH (c);\n")
# pgjdbc's DatabaseMetaData.getIndexInfo, as the driver sends it.
GET_INDEX_INFO = (
    "SELECT tmp.TABLE_CAT, tmp.TABLE_SCHEM, tmp.TABLE_NAME, tmp.NON_UNIQUE, tmp.INDEX_QUALIFIER, tmp.INDEX_NAME, "
    "tmp.TYPE, tmp.ORDINAL_POSITION, trim(both '\"' from pg_catalog.pg_get_indexdef(tmp.CI_OID, tmp.ORDINAL_POSITION, "
    "false)) AS COLUMN_NAME, CASE tmp.AM_NAME   WHEN 'btree' THEN CASE tmp.I_INDOPTION[tmp.ORDINAL_POSITION - 1] & "
    "1::smallint     WHEN 1 THEN 'D'     ELSE 'A'   END   ELSE NULL END AS ASC_OR_DESC, tmp.CARDINALITY, tmp.PAGES, "
    "tmp.FILTER_CONDITION FROM (SELECT NULL AS TABLE_CAT, n.nspname AS TABLE_SCHEM,   ct.relname AS TABLE_NAME, "
    "NOT i.indisunique AS NON_UNIQUE,   NULL AS INDEX_QUALIFIER, ci.relname AS INDEX_NAME,   CASE i.indisclustered "
    "    WHEN true THEN 1    ELSE CASE am.amname       WHEN 'hash' THEN 2      ELSE 3    END   END AS TYPE,   "
    "(information_schema._pg_expandarray(i.indkey)).n AS ORDINAL_POSITION,   ci.reltuples AS CARDINALITY,   "
    "ci.relpages AS PAGES,   pg_catalog.pg_get_expr(i.indpred, i.indrelid) AS FILTER_CONDITION,   ci.oid AS CI_OID,"
    "   i.indoption AS I_INDOPTION,   am.amname AS AM_NAME FROM pg_catalog.pg_class ct   JOIN pg_catalog.pg_namespace "
    "n ON (ct.relnamespace = n.oid)   JOIN pg_catalog.pg_index i ON (ct.oid = i.indrelid)   JOIN pg_catalog.pg_class "
    "ci ON (ci.oid = i.indexrelid)   JOIN pg_catalog.pg_am am ON (ci.relam = am.oid) WHERE true  AND n.nspname = "
    "E'public' AND ct.relname = E'ea') AS tmp ORDER BY NON_UNIQUE, TYPE, INDEX_NAME, ORDINAL_POSITION")
INDEX_OF = "FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid WHERE c.relname = 'ea_c'"
JDBC_FROM = ("FROM pg_catalog.pg_class ct   JOIN pg_catalog.pg_attribute a ON (ct.oid = a.attrelid)   "
             "JOIN pg_catalog.pg_namespace n ON (ct.relnamespace = n.oid)   ")
EXPAND_CASES = [
    ("SELECT (information_schema._pg_expandarray(ARRAY[10, 20])).x, "
     "(information_schema._pg_expandarray(ARRAY[10, 20])).n", "x\tn", ["10\t1", "20\t2"]),
    ("SELECT _pg_expandarray(ARRAY[10, 20]) AS k", "k", ["ARRAY[10, 1]", "ARRAY[20, 2]"]),
    ("SELECT (q.k).x, (q.k).n FROM (SELECT information_schema._pg_expandarray(ARRAY[5, 6]) AS k) q",
     "x\tn", ["5\t1", "6\t2"]),
    # The expansion's columns stand apart from the query's own x.
    ("SELECT s, (information_schema._pg_expandarray(ARRAY['a', 'b'])).x FROM fa WHERE x = 2",
     "s\tx", ["q\ta", "q\tb"]),
    ("SELECT dsadb_vector_array('2 1'), dsadb_vector_array(''), dsadb_vector_array(NULL)",
     "dsadb_vector_array\tdsadb_vector_array\tdsadb_vector_array", ["ARRAY[2, 1]\tARRAY[]\tNULL"]),
    # Text that names the function is text.
    ("SELECT 'information_schema._pg_expandarray(i.indkey) AS k' AS s", "s",
     ["information_schema._pg_expandarray(i.indkey) AS k"]),
    # getPrimaryKeys.
    ("SELECT result.TABLE_CAT, result.TABLE_SCHEM, result.TABLE_NAME, result.COLUMN_NAME, result.KEY_SEQ, "
     "result.PK_NAME FROM (SELECT NULL AS TABLE_CAT, n.nspname AS TABLE_SCHEM,   ct.relname AS TABLE_NAME, "
     "a.attname AS COLUMN_NAME,   (information_schema._pg_expandarray(i.indkey)).n AS KEY_SEQ, "
     "ci.relname AS PK_NAME,   information_schema._pg_expandarray(i.indkey) AS KEYS, a.attnum AS A_ATTNUM " +
     JDBC_FROM + "JOIN pg_catalog.pg_index i ON ( a.attrelid = i.indrelid)   "
     "JOIN pg_catalog.pg_class ci ON (ci.oid = i.indexrelid) WHERE true  AND ct.relname = E'ea' AND "
     "i.indisprimary  ) result where  result.A_ATTNUM = (result.KEYS).x  ORDER BY result.table_name, "
     "result.pk_name, result.key_seq",
     "table_cat\ttable_schem\ttable_name\tcolumn_name\tkey_seq\tpk_name",
     ["NULL\tpublic\tea\ta\t1\tea_pkey", "NULL\tpublic\tea\tb\t2\tea_pkey"]),
    # getIndexInfo's columns.
    ("SELECT tmp.INDEX_NAME, tmp.ORDINAL_POSITION, trim(both '\"' from pg_catalog.pg_get_indexdef(tmp.CI_OID, "
     "tmp.ORDINAL_POSITION, false)) AS COLUMN_NAME FROM (SELECT NOT i.indisunique AS NON_UNIQUE, "
     "ci.relname AS INDEX_NAME, (information_schema._pg_expandarray(i.indkey)).n AS ORDINAL_POSITION, "
     "ci.oid AS CI_OID FROM pg_catalog.pg_class ct   JOIN pg_catalog.pg_namespace n ON (ct.relnamespace = n.oid)"
     "   JOIN pg_catalog.pg_index i ON (ct.oid = i.indrelid)   JOIN pg_catalog.pg_class ci ON "
     "(ci.oid = i.indexrelid) WHERE true  AND ct.relname = E'ea') AS tmp ORDER BY NON_UNIQUE, INDEX_NAME, "
     "ORDINAL_POSITION", "index_name\tordinal_position\tcolumn_name",
     ["ea_pkey\t1\ta", "ea_pkey\t2\tb", "ea_c\t1\tc", "ea_c\t2\tb", "ea_h\t1\tc"]),
    # getIndexInfo whole: a btree's columns ascending, a hash index's none.
    (GET_INDEX_INFO, "table_cat\ttable_schem\ttable_name\tnon_unique\tindex_qualifier\tindex_name\ttype\t"
     "ordinal_position\tcolumn_name\tasc_or_desc\tcardinality\tpages\tfilter_condition",
     ["NULL\tpublic\tea\tFALSE\tNULL\tea_pkey\t3\t1\ta\tA\t0\t1\tNULL",
      "NULL\tpublic\tea\tFALSE\tNULL\tea_pkey\t3\t2\tb\tA\t0\t1\tNULL",
      "NULL\tpublic\tea\tTRUE\tNULL\tea_h\t2\t1\tc\tNULL\t0\t1\tNULL",
      "NULL\tpublic\tea\tTRUE\tNULL\tea_c\t3\t1\tc\tA\t0\t1\tNULL",
      "NULL\tpublic\tea\tTRUE\tNULL\tea_c\t3\t2\tb\tA\t0\t1\tNULL"]),
    # int2vector columns: their text, their numbers from 0, NULL past
    # the end, arithmetic, a join on one, and through a derived table.
    ("SELECT i.indkey, i.indoption, i.indkey[0], i.indkey[1], i.indkey[2], i.indoption[1] & 1, i.indkey[0] + 1 "
     + INDEX_OF, "indkey\tindoption\tindkey\tindkey\tindkey\t?column?\t?column?", ["3 1\t0 0\t3\t1\tNULL\t0\t4"]),
    ("SELECT a.attname FROM pg_attribute a JOIN pg_index i ON a.attrelid = i.indrelid AND a.attnum = i.indkey[1] "
     "JOIN pg_class c ON c.oid = i.indexrelid WHERE c.relname = 'ea_c'", "attname", ["b"]),
    ("SELECT v.k[0], v.k[1] FROM (SELECT i.indkey AS k " + INDEX_OF + ") v", "k\tk", ["3\t1"]),
    # A name's subscript is still its character (pg_dump's typname[0]).
    ("SELECT typname[0], typname[0] = '_' FROM pg_type WHERE typname = '_int4'", "typname\t?column?", ["_\tTRUE"]),
    # getBestRowIdentifier.
    ("SELECT a.attname " + JDBC_FROM + "JOIN (SELECT i.indexrelid, i.indrelid, i.indisprimary,              "
     "information_schema._pg_expandarray(i.indkey) AS keys         FROM pg_catalog.pg_index i) i     "
     "ON (a.attnum = (i.keys).x AND a.attrelid = i.indrelid) WHERE true  AND ct.relname = E'ea' AND "
     "i.indisprimary  ORDER BY a.attnum", "attname", ["b", "a"]),
]
EXPAND_ERRORS = [("SELECT _pg_expandarray(ARRAY[1]), _pg_expandarray(ARRAY[2])", "0A000"),
                 ("SELECT dsadb_vector_array('2 x')", "22P02"), ("SELECT dsadb_vector_array(1)", "42804"),
                 ("SELECT 1, (_pg_expandarray(ARRAY[1])).n + 1", "0A000")]
checks = 0
for sql, header, rows in EXPAND_CASES:
    run = subprocess.run([CLI], input=EXPAND_SETUP + sql + ";\n", capture_output=True, text=True)
    assert run.returncode == 0, (sql, run.stderr)
    got = run.stdout.splitlines()[6:]
    assert got == [header] + rows, (sql, got, [header] + rows)
    checks += 1
for sql, state in EXPAND_ERRORS:
    run = subprocess.run([CLI], input=SETUP + sql + ";\n", capture_output=True, text=True)
    assert (" %s " % state) in run.stdout + run.stderr, (sql, run.stdout, run.stderr)
    checks += 1
for sql, header, rows in CASES:
    run = subprocess.run([CLI], input=SETUP + sql + ";\n", capture_output=True, text=True)
    assert run.returncode == 0, (sql, run.stderr)
    got = run.stdout.splitlines()[3:]
    assert got == [header] + rows, (sql, got, [header] + rows)
    checks += 1
for model, sql, header, rows in MODEL_CASES:
    run = subprocess.run([CLI], input=SETUP + "SET boolean_text = %s;\n" % model + sql + ";\n", capture_output=True,
                         text=True)
    assert run.returncode == 0, (sql, run.stderr)
    got = run.stdout.splitlines()[4:]
    assert got == [header] + rows, (model, sql, got, [header] + rows)
    checks += 1
for sql, state in ERRORS:
    run = subprocess.run([CLI], input=SETUP + sql + ";\n", capture_output=True, text=True)
    assert (" %s " % state) in run.stdout + run.stderr, (sql, run.stdout, run.stderr)
    checks += 1
print("PostgreSQL functions: %d checks passed" % checks)
