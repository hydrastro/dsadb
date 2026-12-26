#!/usr/bin/env python3
"""jsonpath (src/jsonpath.c, docs/sql-json.md#jsonpath): PostgreSQL 16's, over JSONB.

Every path of tests/jsonpath_postgres16.txt (hand-written cases of every
part of the language and its errors, seeded random paths, arithmetic) must
give PostgreSQL's answers over its documents: @?, @@,
jsonb_path_query_array silent and not, jsonb_path_match, _query_first and
_exists (errors by their SQLSTATE), jsonb_path_query's rows, and
CAST(p AS jsonpath) its text. Then
the JSONB index: @? and @@ on an indexed column (a JSONB SEARCH) find the
rows a scan finds, over seeded random documents and paths, as rows are
written between the queries, with literal and parameter paths, and narrow
the rows to the ones that may answer; then parameters, NULLs, CHECK
constraints, the path cache and text search's @@ beside jsonpath's.

Usage: jsonpath.py DSADB_MODULE.so
"""
import importlib.util
import json
import os
import random
import re
import sys

CHECKS = [0]
HERE = os.path.dirname(os.path.abspath(__file__))
KEYS = ['a', 'b', 'c', 'd', 'x', 'name', 'kids', 'age', 'tags', 'items', 'p', 'id', 'k', 'aa', 't']
QUERIES = [
    "SELECT CAST(CAST(? AS JSONB) @? ? AS TEXT)",
    "SELECT CAST(CAST(? AS JSONB) @@ ? AS TEXT)",
    "SELECT CAST(jsonb_path_query_array(CAST(? AS JSONB), ?, CAST(? AS JSONB), true) AS TEXT)",
    "SELECT CAST(jsonb_path_query_array(CAST(? AS JSONB), ?, CAST(? AS JSONB)) AS TEXT)",
    "SELECT CAST(jsonb_path_match(CAST(? AS JSONB), ?, CAST(? AS JSONB)) AS TEXT)",
    "SELECT CAST(jsonb_path_query_first(CAST(? AS JSONB), ?, CAST(? AS JSONB)) AS TEXT)",
    "SELECT CAST(jsonb_path_exists(CAST(? AS JSONB), ?, CAST(? AS JSONB)) AS TEXT)",
]


def check(ok, what):
    CHECKS[0] += 1
    if not ok:
        raise AssertionError(what)


def load(path):
    spec = importlib.util.spec_from_file_location('dsadb', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def connect(dsadb):
    db = dsadb.connect()
    db.execute("SET boolean_text = postgresql")
    return db


def answer(dsadb, db, sql, args):
    try:
        return db.execute(sql, args)[0][0]
    except dsadb.Error as e:
        return '!' + (e.sqlstate or '?')


def fixture():
    with open(os.path.join(HERE, 'jsonpath_postgres16.txt'), encoding='utf-8') as f:
        lines = [line for line in f if not line.startswith('#')]
    docs = json.loads(lines[0])['documents']
    variables = json.loads(lines[1])['vars']
    count = json.loads(lines[2])['answers']
    answers = [json.loads(line) for line in lines[3:3 + count]]
    paths = [json.loads(line) for line in lines[4 + count:]]
    check(len(paths) == json.loads(lines[3 + count])['paths'], 'the fixture is whole')
    return docs, variables, answers, paths


# jsonb_path_query's rows, gathered in their order: the array's text.
ROWS = ("SELECT CAST(COALESCE(jsonb_agg(v ORDER BY n), CAST('[]' AS JSONB)) AS TEXT) FROM "
        "jsonb_path_query(CAST(? AS JSONB), ?, CAST(? AS JSONB), true) WITH ORDINALITY AS q(v, n)")


def corpus(dsadb):
    """PostgreSQL's answers, path by path and document by document."""
    docs, variables, answers, paths = fixture()
    db = connect(dsadb)
    asked = 0
    for path, text, marks in paths:
        check(answer(dsadb, db, "SELECT CAST(? AS jsonpath)", (path,)) == text, ('the text', path, text))
        for d, mark in enumerate(marks):
            if mark < 0:
                continue
            want = list(answers[mark])
            if want[3] == '=':
                want[3] = want[2]
            for k, sql in enumerate(QUERIES):
                args = (docs[d], path) if k < 2 else (docs[d], path, variables)
                got = answer(dsadb, db, sql, args)
                check(got == want[k], (path, docs[d], sql, got, want[k]))
                asked += 1
            got = answer(dsadb, db, ROWS, (docs[d], path, variables))
            check(got == want[2], (path, docs[d], 'jsonb_path_query', got, want[2]))
            asked += 1
    db.close()
    print('jsonpath: %d answers of PostgreSQL 16 for %d paths over %d documents, and the paths\' text' %
          (asked, len(paths), len(docs)))


# ---- the index ----------------------------------------------------------------

def scalar(rng):
    return rng.choice([0, 1, 2, 3, -1, 1.5, 7, 30, 'x', 'a', 'Ann', 'text', '', True, False, None])


def document(rng, depth=0):
    k = rng.random()
    if depth > 2 or k < 0.25:
        return scalar(rng)
    if k < 0.5:
        return [document(rng, depth + 1) for _ in range(rng.randint(0, 3))]
    return dict((rng.choice(KEYS), document(rng, depth + 1)) for _ in range(rng.randint(0, 4)))


def value(rng):
    return rng.choice(['1', '2', '0', '-1', '1.5', '7', '30', '"x"', '"a"', '"Ann"', '"text"', 'true', 'false', 'null'])


def chain(rng, depth, inside):
    s = '@' if inside and rng.random() < 0.7 else '$'
    for _ in range(rng.randint(0, 3)):
        k = rng.random()
        if k < 0.45:
            s += '.' + rng.choice(KEYS)
        elif k < 0.55:
            s += '[*]'
        elif k < 0.6:
            s += '[%d]' % rng.randint(0, 2)
        elif k < 0.63:
            s += '[last]'
        elif k < 0.67:
            s += '.*'
        elif k < 0.7:
            s += '.**'
        elif k < 0.82 and depth < 2:
            s += ' ? (%s)' % predicate(rng, depth + 1, True)
        elif k < 0.9:
            s += '.' + rng.choice(['size()', 'type()', 'abs()', 'floor()', 'keyvalue()'])
        else:
            s += '.' + rng.choice(KEYS)
    return s


def predicate(rng, depth, inside):
    k = rng.random()
    if k < 0.5:
        right = value(rng) if rng.random() < 0.85 else chain(rng, depth, inside)
        return '%s %s %s' % (chain(rng, depth, inside), rng.choice(['==', '==', '!=', '<', '>=']), right)
    if k < 0.6:
        return 'exists(%s)' % chain(rng, depth, inside)
    if k < 0.66:
        return '%s starts with "%s"' % (chain(rng, depth, inside), rng.choice(['a', 'x', 'A', '']))
    if k < 0.7:
        return '%s like_regex "%s"' % (chain(rng, depth, inside), rng.choice(['^a', 'x', 'n$']))
    if k < 0.8 and depth < 3:
        return '%s && %s' % (predicate(rng, depth + 1, inside), predicate(rng, depth + 1, inside))
    if k < 0.9 and depth < 3:
        return '%s || %s' % (predicate(rng, depth + 1, inside), predicate(rng, depth + 1, inside))
    if k < 0.95:
        return '!(%s)' % predicate(rng, depth + 1, inside)
    return '(%s) is unknown' % predicate(rng, depth + 1, inside)


def random_path(rng):
    s = chain(rng, 0, False) if rng.random() < 0.5 else predicate(rng, 1, False)
    return ('strict ' if rng.random() < 0.25 else '') + s


def ids(dsadb, db, sql, args):
    try:
        return [r[0] for r in db.execute(sql, args)]
    except dsadb.Error as e:
        return '!' + (e.sqlstate or '?')


def index(dsadb, rng):
    """@? and @@ through a JSONB index find what a scan finds."""
    _, _, _, paths = fixture()
    # The paths PostgreSQL reads, without variables (which @? and @@ do not have).
    fixed = [p for p, text, _ in paths if not (text or '!').startswith('!') and not re.search(r'\$["\w]', p)]
    db = connect(dsadb)
    db.execute('CREATE TABLE x(id INTEGER PRIMARY KEY, j JSONB)')
    db.execute('CREATE TABLE y(id INTEGER PRIMARY KEY, j JSONB)')
    docs = {}
    for i in range(1, 401):
        docs[i] = json.dumps(document(rng))
        db.execute('INSERT INTO x VALUES (?, ?)', (i, docs[i]))
        db.execute('INSERT INTO y VALUES (?, ?)', (i, docs[i]))
    db.execute('CREATE INDEX xj ON x USING GIN (j)')
    next_id = 401
    searches = narrowed = 0
    for round_ in range(1400):
        k = rng.random()
        if k < 0.1:
            docs[next_id] = json.dumps(document(rng))
            for t in ('x', 'y'):
                db.execute('INSERT INTO %s VALUES (?, ?)' % t, (next_id, docs[next_id]))
            next_id += 1
        elif k < 0.2 and docs:
            i = rng.choice(sorted(docs))
            docs[i] = json.dumps(document(rng))
            for t in ('x', 'y'):
                db.execute('UPDATE %s SET j = ? WHERE id = ?' % t, (docs[i], i))
        elif k < 0.25 and docs:
            i = rng.choice(sorted(docs))
            del docs[i]
            for t in ('x', 'y'):
                db.execute('DELETE FROM %s WHERE id = ?' % t, (i,))
        path = rng.choice(fixed) if rng.random() < 0.4 else random_path(rng)
        op = rng.choice(['@?', '@@'])
        if rng.random() < 0.5:
            literal = "'" + path.replace("'", "''") + "'"
            sql, args = 'SELECT id FROM {t} WHERE j %s %s ORDER BY id' % (op, literal), ()
        else:
            sql, args = 'SELECT id FROM {t} WHERE j %s ? ORDER BY id' % op, (path,)
        got = ids(dsadb, db, sql.replace('{t}', 'x'), args)
        want = ids(dsadb, db, sql.replace('{t}', 'y'), args)
        check(got == want, (sql, path, got, want))
        searches += 1
        if round_ % 7 == 0 and not isinstance(want, str):
            plan = db.execute('EXPLAIN ANALYZE ' + sql.replace('{t}', 'x'), args)[0]
            check('JSONB SEARCH USING INDEX xj' in plan[0], ('the index answers', path, plan))
            if plan[-8] == 'text':
                check(plan[-4] >= len(want), ('no row is missed', path, plan, len(want)))
                narrowed += plan[-4] < len(docs)
        if round_ % 200 == 0:
            check(db.integrity_check() is None, 'integrity')
    check(narrowed > 50, ('the index narrows', narrowed))
    # The terms' plans: exact for a member's value, none for what no path
    # names, nothing for a path no document has.
    db.execute('DELETE FROM x')
    for i in range(1, 501):
        db.execute('INSERT INTO x VALUES (?, ?)', (i, json.dumps({'a': i % 7, 'b': {'c': 'v%d' % (i % 13)},
                                                                   't': [i % 3, 'x']})))
    count = lambda test: sum(1 for i in range(1, 501) if test(i))
    for path, op, rows_, candidates in [
            ('$.a == 3', '@@', count(lambda i: i % 7 == 3), None),
            ('$.b.c == "v5" && $.a == 3', '@@', count(lambda i: i % 13 == 5 and i % 7 == 3), None),
            ('$.b.c == "v5" || $.a == 3', '@@', count(lambda i: i % 13 == 5 or i % 7 == 3), None),
            ('$.t[*] ? (@ == 2)', '@?', count(lambda i: i % 3 == 2), None), ('$.nope', '@?', 0, None),
            ('$.a > 3', '@@', count(lambda i: i % 7 > 3), 500),
            ('$.b ? (@.c starts with "v1")', '@?', count(lambda i: i % 13 in (1, 10, 11, 12)), 500),
            ('$.t', '@@', 0, None)]:
        sql = "SELECT count(*) FROM x WHERE j %s '%s'" % (op, path)
        check(db.execute(sql) == [(rows_,)], (sql, db.execute(sql), rows_))
        plan = db.execute('EXPLAIN ANALYZE ' + sql)[0]
        check(plan[-8] == 'text' and plan[-4] == (rows_ if candidates is None else candidates), (sql, plan))
    for path, op in [('$.**', '@?'), ('$.* == 1', '@@'), ('!($.a == 1)', '@@'), ('$.a == 1', '@?')]:
        plan = db.execute("EXPLAIN ANALYZE SELECT count(*) FROM x WHERE j %s '%s'" % (op, path))[0]
        check(plan[-8] == 'none', (path, op, 'reads the table', plan))
    db.close()
    print('jsonpath: %d searches through a JSONB index, as rows change, find what a scan finds (%d narrowed)' %
          (searches, narrowed))


def rest(dsadb):
    """Parameters, NULLs, constraints, the cache, and text search's @@."""
    db = connect(dsadb)
    one = lambda sql, args=(): db.execute(sql, args)[0][0]
    check(one("SELECT CAST(NULL AS JSONB) @? '$'") is None, 'NULL in')
    check(one("SELECT CAST('{}' AS JSONB) @? CAST(NULL AS TEXT)") is None, 'a NULL path')
    check(one("SELECT jsonb_path_query_first('[1]', '$[1]')") is None, 'no item, NULL')
    check(one("SELECT jsonb_path_exists('{\"a\": 1}', '$.a ? (@ == $v)', ?)", ('{"v": 1}',)) is True, 'vars')
    check(answer(dsadb, db, "SELECT jsonb_path_exists('{}', '$', '[]')", ()) == '!22023', 'vars must be an object')
    check(answer(dsadb, db, "SELECT CAST('$.' AS jsonpath)", ()) == '!42601', 'a syntax error')
    check(answer(dsadb, db, "SELECT CAST('$ ? (@ like_regex \"(\")' AS jsonpath)", ()) == '!2201B', 'a bad pattern')
    check(one("SELECT '$.a ? (@ > 1)'::jsonpath") == '$."a"?(@ > 1)', 'PostgreSQL\'s cast')
    check(one("SELECT CAST(? AS JSONB) @? CAST(? AS jsonpath)", ('{"a": [1, 2]}', 'strict $.a[1]')) is True, 'cast')
    check(one("SELECT to_tsvector('english', 'cats sat') @@ to_tsquery('english', 'cat')") is True,
          'text search keeps @@')
    check(one("SELECT CAST('{\"a\": true}' AS JSONB) @@ '$.a'") is True, 'jsonpath\'s @@')
    db.execute("CREATE TABLE c(id INTEGER PRIMARY KEY, j JSONB CHECK (j @? '$.name ? (@ starts with \"A\")'))")
    db.execute("INSERT INTO c VALUES (1, ?)", ('{"name": "Ann"}',))
    check(answer(dsadb, db, "INSERT INTO c VALUES (2, ?)", ('{"name": "Bo"}',)) == '!23514', 'a CHECK refuses')
    # More paths than the cache keeps, again and again: each its own answer.
    rng = random.Random(7)
    paths = ['$.k%d ? (@ == %d)' % (i, i) for i in range(40)]
    for _ in range(400):
        i = rng.randrange(40)
        doc = json.dumps({'k%d' % i: i if rng.random() < 0.5 else -i})
        want = 'true' if json.loads(doc)['k%d' % i] == i else 'false'
        check(one("SELECT CAST(CAST(? AS JSONB) @? ? AS TEXT)", (doc, paths[i])) == want, (doc, paths[i]))
    # A path in a prepared statement's parameter, a document from a table.
    db.execute("CREATE TABLE d(id INTEGER PRIMARY KEY, j JSONB)")
    db.execute("INSERT INTO d VALUES (1, '{\"a\": [1, 2, 3]}'), (2, '{\"a\": []}'), (3, NULL)")
    check(db.execute("SELECT id, jsonb_path_query_array(j, '$.a[*] ? (@ > 1)') FROM d ORDER BY id") ==
          [(1, '[2, 3]'), (2, '[]'), (3, None)], 'over a table')
    check(db.execute("SELECT id FROM d WHERE jsonb_path_exists(j, ?) ORDER BY id", ('$.a[0]',)) == [(1,)], 'in WHERE')
    # jsonb_path_query: in FROM, laterally, and in a select list.
    check(db.execute("SELECT d.id, q.v FROM d, jsonb_path_query(d.j, '$.a[*] ? (@ > $m)', '{\"m\": 1}') AS q(v) "
                     "ORDER BY 1, 2") == [(1, '2'), (1, '3')], 'laterally')
    check(db.execute("SELECT id, jsonb_path_query(j, 'lax $.a[last]') FROM d ORDER BY id") == [(1, '3')], 'listed')
    check(db.execute("SELECT * FROM jsonb_path_query('{\"a\": {\"b\": 1}}', '$.*')") == [('{"b": 1}',)], 'FROM')
    check(answer(dsadb, db, "SELECT * FROM jsonb_path_query('[1]', 'strict $.a')", ()) == '!2203A', 'its errors')
    check(db.execute("SELECT jsonb_path_exists_tz('[1]', '$[0]'), CAST(jsonb_path_query_array_tz('[1]', '$') AS TEXT)")
          == [(True, '[[1]]')], 'the _tz forms')
    db.close()
    print('jsonpath: NULLs, variables, casts, a CHECK, the path cache, jsonb_path_query and text search\'s @@')


def main():
    dsadb = load(sys.argv[1])
    corpus(dsadb)
    index(dsadb, random.Random(26122026))
    rest(dsadb)
    print('jsonpath: %d checks passed' % CHECKS[0])


if __name__ == '__main__':
    main()
