#!/usr/bin/env python3
"""PostgreSQL's dialect of regular expressions: ~, ~*, !~, !~* and the
regexp_ functions, each statement's values as PostgreSQL 16 gives them.

Newlines are ordinary for . unless the n, p or w option says otherwise;
POSIX classes in brackets; \\w as [[:alnum:]_]; \\m \\M \\y \\Y \\A \\Z;
\\x and \\u escapes; ] and } as themselves; embedded (?i) and ***=;
regexp_replace's first match unless 'g', its options argument, and its
replacement's \\1 and \\&.

Usage: pg_regex.py DSADB_MODULE.so
"""
import importlib.util
import sys

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)

CASES = [
    ("SELECT regexp_replace('aaa', 'a', 'b')",
     ('baa',)),
    ("SELECT regexp_replace('aaa', 'a', 'b', 'g')",
     ('bbb',)),
    ("SELECT regexp_replace('aAa', 'a', 'b', 'gi')",
     ('bbb',)),
    ("SELECT regexp_replace('abcabc', '(b)(c)', '\\2\\1', 'g')",
     ('acbacb',)),
    ("SELECT regexp_replace('abc', 'B', 'x', 'i')",
     ('axc',)),
    ("SELECT regexp_replace('aaa', 'a', 'b', 2)",
     ('aba',)),
    ("SELECT regexp_replace('aaa', 'a', 'b', 1, 2)",
     ('aba',)),
    ("SELECT regexp_replace('aaa', 'a', 'b', 1, 0, 'i')",
     ('bbb',)),
    ("SELECT regexp_replace('foobarbaz', 'b(..)', 'X\\1Y', 'g')",
     ('fooXarYXazY',)),
    ("SELECT regexp_replace('hello world', '\\s+', '_')",
     ('hello_world',)),
    ("SELECT regexp_replace('Thomas', '.[mN]a.', 'M')",
     ('ThM',)),
    ("SELECT regexp_count('ABCABCAXYaxy', 'A.')",
     (3,)),
    ("SELECT regexp_substr('ABCABCAXYaxy', 'A.', 1, 3)",
     ('AX',)),
    ("SELECT regexp_instr('ABCABCAXYaxy', 'A.', 1, 3)",
     (7,)),
    ("SELECT regexp_like('Hello World', 'world', 'i')",
     (True,)),
    ("SELECT 'abc' ~ 'b', 'abc' ~* 'B', 'abc' !~ 'x'",
     (True, True, True)),
    ("SELECT E'a\\nb' ~ 'a.b', E'a\\nb' ~ '^b', E'a\\nb' ~ 'a$'",
     (True, False, False)),
    ("SELECT 'abc' ~ '[[:alpha:]]+', 'ab12' ~ '^[[:alnum:]]+$', 'a b' ~ '[[:space:]]'",
     (True, True, True)),
    ("SELECT 'aaa' ~ 'a{2}', 'abc' ~ '(b)\\1', 'abcabc' ~ '(abc)\\1'",
     (True, False, True)),
    ("SELECT 'ABC' ~* 'abc', 'Abc' !~* 'ABC', 'x.y' ~ 'x\\.y', '1.5' ~ '^\\d+\\.\\d+$'",
     (True, False, True, True)),
    ("SELECT 'hello' ~ 'l+?', 'test@example.com' ~ '^[^@]+@[^@]+\\.[a-z]{2,}$'",
     (True, True)),
    ("SELECT 'café' ~ 'caf.', 'naïve' ~* 'NAÏVE'",
     (True, True)),
    ("SELECT 'Hello World' ~ '\\mWorld\\M', 'HelloWorld' ~ '\\mWorld', 'a_b c' ~ '\\y_b', 'abc' ~ '\\Ab', 'abc' ~ 'c\\Z'",
     (True, False, False, False, True)),
    ("SELECT 'x]y' ~ ']', 'x}y' ~ 'x}', 'a]b' ~ '[]a]+', 'a[b' ~ '[[]'",
     (True, True, True, True)),
    ("SELECT 'ABC' ~ '(?i)abc', 'abc' ~ '***=a.c', 'a.c' ~ '***=a.c'",
     (True, False, True)),
    ("SELECT 'tab\tx' ~ '\\x09', 'A' ~ '\\u0041', 'a1_$' ~ '^\\w+\\$$', 'a$' ~ '\\w\\W'",
     (True, True, True, True)),
    ("SELECT regexp_replace('a.b.c', '\\.', '-', 'g'), regexp_replace('2020-01-31', '(\\d+)-(\\d+)-(\\d+)', '\\3/\\2/\\1')",
     ('a-b-c', '31/01/2020')),
    ("SELECT regexp_replace('hello', 'l', '[\\&]', 'g'), regexp_replace('x', 'x', 'a\\\\b'), regexp_replace('aaa', 'A', 'b', 'gi')",
     ('he[l][l]o', 'a\\b', 'bbb')),
    ("SELECT regexp_replace(E'a\\nb', 'a.b', 'X'), regexp_replace(E'a\\nb', 'a.b', 'X', 'n'), regexp_replace(E'x\\ny', '^y', 'Y', 'n')",
     ('X', 'a\nb', 'x\nY')),
    ("SELECT regexp_count(E'a\\nb a', 'a.'), regexp_like(E'A\\nB', 'a.b', 'i'), regexp_instr('abcabc', 'c', 1, 2), regexp_substr('abcabc', '[bc]+', 1, 2)",
     (1, True, 6, 'bc')),
    ("SELECT 'ab12' ~ '^[[:alpha:]]+[[:digit:]]+$', 'A-z' ~ '^[[:upper:]][[:punct:]][[:lower:]]$', ' \\t' ~ '^[[:blank:]]+$', 'af09' ~ '^[[:xdigit:]]+$'",
     (True, True, False, True)),
    ("SELECT regexp_replace('one two  three', '\\s+', ' ', 'g'), regexp_replace('CamelCaseString', '([a-z])([A-Z])', '\\1_\\2', 'g')",
     ('one two three', 'Camel_Case_String')),
]

db = dsadb.connect()
for sql, want in CASES:
    got = db.execute(sql)
    assert got == [want], (sql, got, want)
for sql, state in (("SELECT 'a' ~ '[[:nope:]]'", "2201B"), ("SELECT regexp_replace('a', 'a', 'b', 'z')", "22023"),
                   ("SELECT regexp_count('aa', 'a', 1, 'g')", "22023")):
    try:
        db.execute(sql)
        raise AssertionError("no error: " + sql)
    except dsadb.Error as e:
        assert e.sqlstate == state, (sql, e.sqlstate, str(e))
print("PostgreSQL regular expressions: %d statements agree" % (len(CASES) + 3))
