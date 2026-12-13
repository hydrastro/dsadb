#!/usr/bin/env python3
"""Full-text search: PostgreSQL's text search functions against PostgreSQL
16's own results (tests/fts_postgres16.txt), and MySQL's MATCH ... AGAINST
against its rules.

* to_tsvector with the english (Snowball stemmer, stop words) and simple
  configurations, over documents with URLs, e-mail addresses, versions,
  hyphenated words, entities and tags.
* to_tsquery, plainto_tsquery, phraseto_tsquery, websearch_to_tsquery, @@
  (phrases, prefixes, weights, negation) and ts_rank with normalizations.
* Casts to tsvector and tsquery, setweight, strip, errors.
* The parser against PostgreSQL 16 on random strings of letters, digits,
  punctuation, tags, entities, URLs, numbers and other scripts
  (tests/fts_parser_postgres16.txt): to_tsvector, plainto_tsquery,
  phraseto_tsquery, websearch_to_tsquery and to_tsquery (or its error).
* ts_headline against PostgreSQL 16's headlines (tests/headline_postgres16.txt):
  covers, MaxWords, MinWords, ShortWord, HighlightAll, MaxFragments and
  FragmentDelimiter, selectors, tags, entities, URLs, phrases, prefixes,
  negation; option errors with PostgreSQL's SQLSTATEs.
* MATCH (columns) AGAINST ('words' [IN NATURAL LANGUAGE MODE | IN BOOLEAN
  MODE]) with + - * " ( ) > < ~, in WHERE and as a score.

Usage: fts.py DSADB_MODULE.so
"""
import importlib.util
import os
import random
import sys


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def raises(dsadb, db, sql, state=None):
    try:
        db.execute(sql)
    except dsadb.Error as e:
        assert state is None or e.sqlstate == state, (sql, str(e), e.sqlstate, state)
        return
    raise AssertionError("expected an error: " + sql)


def fixture():
    docs, pairs = [], []
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fts_postgres16.txt")
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line or line.startswith("#"):
                continue
            fields = line.split("\t")
            if fields[0] == "D":
                docs.append(fields[1:])
            else:
                pairs.append(fields[1:])
    return docs, pairs


def postgres(dsadb):
    db = dsadb.connect(memory_limit=256 * 1024 * 1024)
    docs, pairs = fixture()
    db.execute("CREATE TABLE docs (id INTEGER PRIMARY KEY, s TEXT)")
    for i, (text, english, simple) in enumerate(docs):
        db.execute("INSERT INTO docs VALUES (?, ?)", (i, text))
    rows = db.execute("SELECT id, to_tsvector('english', s), to_tsvector('simple', s) FROM docs ORDER BY id")
    for (i, english, simple), (text, want_english, want_simple) in zip(rows, docs):
        assert english == want_english, (text, english, want_english)
        assert simple == want_simple, (text, simple, want_simple)
    checks = 2 * len(docs)
    db.execute("CREATE TABLE pairs (id INTEGER PRIMARY KEY, d TEXT, q TEXT)")
    for i, (d, q) in enumerate(p[:2] for p in pairs):
        db.execute("INSERT INTO pairs VALUES (?, ?, ?)", (i, d, q))
    rows = db.execute(
        "SELECT id, to_tsquery('english', q), plainto_tsquery('english', d), phraseto_tsquery('english', d), "
        "websearch_to_tsquery('english', replace(replace(d, ' the ', ' or '), ' a ', ' -')), "
        "to_tsvector('english', d) @@ to_tsquery('english', q), "
        "ts_rank(to_tsvector('english', d), to_tsquery('english', q)), "
        "ts_rank(to_tsvector('english', d), to_tsquery('english', q), 37), "
        "ts_rank(setweight(to_tsvector('english', d), 'B'), plainto_tsquery('english', q)) FROM pairs ORDER BY id")
    for row, want in zip(rows, pairs):
        d, q = want[:2]
        for k in range(4):
            assert row[1 + k] == want[2 + k], (d, q, k, row[1 + k], want[2 + k])
        assert row[5] == (want[6] == "t"), (d, q, row[5], want[6])
        for k in range(3):
            # PostgreSQL's float4 ranks, rounded to 5 places.
            assert abs(row[6 + k] - float(want[7 + k])) <= 2e-5, (d, q, k, row[6 + k], want[7 + k])
        checks += 8
    return checks


def rules(dsadb):
    db = dsadb.connect()
    checks = 0
    cases = [
        ("SELECT to_tsvector('english', 'The running dogs')", "'dog':3 'run':2"),
        ("SELECT to_tsvector('simple', 'The running dogs')", "'dogs':3 'running':2 'the':1"),
        ("SELECT to_tsvector('The running dogs')", "'dog':3 'run':2"),
        ("SELECT CAST('b:2 a:1 a:3' AS tsvector)", "'a':1,3 'b':2"),
        ("SELECT 'cat:1A,2 dog'::tsvector", "'cat':1A,2 'dog'"),
        ("SELECT CAST('fat & (rat | !cat)' AS tsquery)", "'fat' & ( 'rat' | !'cat' )"),
        ("SELECT setweight(to_tsvector('simple', 'x y'), 'A')", "'x':1A 'y':2A"),
        ("SELECT strip('a:1,2 b:3'::tsvector)", "'a' 'b'"),
        ("SELECT to_tsquery('english', 'supernovae & stars:*')", "'supernova' & 'star':*"),
        ("SELECT plainto_tsquery('english', 'The Fat Rats')", "'fat' & 'rat'"),
        ("SELECT phraseto_tsquery('english', 'The Fat Rats')", "'fat' <-> 'rat'"),
        ("SELECT phraseto_tsquery('english', 'cat and rat')", "'cat' <2> 'rat'"),
        ("SELECT websearch_to_tsquery('english', '\"supernovae stars\" -crab or galaxy')",
         "'supernova' <-> 'star' & !'crab' | 'galaxi'"),
        ("SELECT to_tsvector('english', 'fat cats ate rats') @@ to_tsquery('english', 'cat & rat')", True),
        ("SELECT to_tsvector('english', 'fat cats ate rats') @@ to_tsquery('english', 'cat <-> rat')", False),
        ("SELECT to_tsvector('english', 'fat cats ate rats') @@ to_tsquery('english', 'cat <2> rat')", True),
        ("SELECT to_tsvector('english', 'fat cats ate rats') @@ to_tsquery('english', 'ca:*')", True),
        ("SELECT to_tsvector('english', 'fat cats ate rats') @@ to_tsquery('english', '!dog')", True),
        ("SELECT 'fat cats ate rats' @@ 'cat & rat'", True),
        ("SELECT setweight(to_tsvector('english', 'cat'), 'A') @@ to_tsquery('english', 'cat:B')", False),
        ("SELECT setweight(to_tsvector('english', 'cat'), 'A') @@ to_tsquery('english', 'cat:AB')", True),
        ("SELECT to_tsquery('english', 'the & a')", ""),
    ]
    for sql, want in cases:
        got = db.execute(sql)[0][0]
        assert got == want, (sql, got, want)
        checks += 1
    rank = db.execute("SELECT ts_rank(to_tsvector('cats running'), to_tsquery('cat & run'))")[0][0]
    assert abs(rank - 0.09910322) < 1e-7, rank
    raises(dsadb, db, "SELECT to_tsvector('klingon', 'x')", "42704")
    raises(dsadb, db, "SELECT to_tsquery('english', 'a &')", "42601")
    raises(dsadb, db, "SELECT CAST('a:0' AS tsvector)")
    raises(dsadb, db, "SELECT setweight(to_tsvector('x'), 'E')")
    # A text search column, filled and searched.
    db.execute("CREATE TABLE notes (id INTEGER PRIMARY KEY, body TEXT, tsv tsvector)")
    words = ["database", "index", "query", "planner", "vector", "search", "join", "latency", "cache", "row"]
    rng = random.Random(3)
    texts = {}
    for i in range(200):
        text = " ".join(rng.choice(words) for _ in range(rng.randint(1, 8)))
        texts[i] = text
        db.execute("INSERT INTO notes VALUES (?, ?, to_tsvector('english', ?))", (i, text, text))
    for _ in range(60):
        a, b = rng.sample(words, 2)
        got = [r[0] for r in db.execute("SELECT id FROM notes WHERE tsv @@ to_tsquery('english', ?) ORDER BY id",
                                        ("%s & !%s" % (a, b),))]
        want = [i for i in sorted(texts) if a in texts[i].split() and b not in texts[i].split()]
        assert got == want, (a, b, got, want)
        checks += 1
    return checks + 5


def mysql(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE art (id INT PRIMARY KEY, title VARCHAR(200), body TEXT, FULLTEXT (title, body))")
    db.execute("INSERT INTO art VALUES (1, 'MySQL Tutorial', 'DBMS stands for DataBase ...'), "
               "(2, 'How To Use MySQL Well', 'After you went through a tutorial'), "
               "(3, 'Optimizing MySQL', 'In this tutorial we show how to optimize'), "
               "(4, '1001 MySQL Tricks', '1. Never run mysqld as root. 2. ...'), "
               "(5, 'MySQL vs. YourSQL', 'In the following database comparison'), "
               "(6, 'MySQL Security', 'When configured properly, MySQL is secure')")
    checks = 0

    def ids(where):
        return [r[0] for r in db.execute("SELECT id FROM art WHERE %s ORDER BY id" % where)]

    assert ids("MATCH (title, body) AGAINST ('database')") == [1, 5]
    assert ids("MATCH (title, body) AGAINST ('database' IN NATURAL LANGUAGE MODE)") == [1, 5]
    assert ids("MATCH (title, body) AGAINST ('+MySQL -YourSQL' IN BOOLEAN MODE)") == [1, 2, 3, 4, 6]
    assert ids("MATCH (title, body) AGAINST ('\"database comparison\"' IN BOOLEAN MODE)") == [5]
    assert ids("MATCH (title, body) AGAINST ('tutor*' IN BOOLEAN MODE)") == [1, 2, 3]
    assert ids("MATCH (title, body) AGAINST ('+tutorial +(optimize show)' IN BOOLEAN MODE)") == [3]
    assert ids("NOT MATCH (title, body) AGAINST ('mysql')") == []
    assert ids("MATCH (title) AGAINST ('security') OR id = 1") == [1, 6]
    scores = db.execute("SELECT id, MATCH (title, body) AGAINST ('tutorial database') FROM art ORDER BY id")
    assert [s > 0 for _, s in scores] == [True, True, True, False, True, False], scores
    assert scores[0][1] > scores[1][1], scores
    # Words under three letters and stop words are not indexed.
    assert ids("MATCH (title, body) AGAINST ('to')") == []
    assert ids("MATCH (title, body) AGAINST ('the' IN BOOLEAN MODE)") == []
    checks += 11
    return checks


def unescape(s):
    out, i = [], 0
    while i < len(s):
        if s[i] == "\\" and i + 1 < len(s):
            out.append({"t": "\t", "n": "\n", "r": "\r"}.get(s[i + 1], s[i + 1]))
            i += 2
        else:
            out.append(s[i])
            i += 1
    return "".join(out)


def parser(dsadb):
    db = dsadb.connect(memory_limit=256 * 1024 * 1024)
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fts_parser_postgres16.txt")
    checks = 0
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.startswith("#"):
                continue
            fields = [unescape(x) for x in line.rstrip("\n").split("\t")]
            kind, text = fields[0], fields[1]
            if kind == "V":
                got = list(db.execute("SELECT to_tsvector('english', ?), to_tsvector('simple', ?)", (text, text))[0])
                assert got == fields[2:4], (text, got, fields[2:4])
                checks += 2
                continue
            got = list(db.execute("SELECT plainto_tsquery('english', ?), phraseto_tsquery('english', ?), "
                                  "websearch_to_tsquery('english', ?), plainto_tsquery('simple', ?)",
                                  (text, text, text, text))[0])
            try:
                strict = db.execute("SELECT to_tsquery('english', ?)", (text,))[0][0]
            except dsadb.Error:
                strict = "ERROR"
            got.insert(3, strict)
            assert got == fields[2:7], (text, got, fields[2:7])
            checks += 5
    return checks


def headlines(dsadb):
    db = dsadb.connect(memory_limit=256 * 1024 * 1024)
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "headline_postgres16.txt")
    checks = 0
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.startswith("#"):
                continue
            config, document, query, options, want = (unescape(x) for x in line.rstrip("\n").split("\t"))
            got = db.execute("SELECT ts_headline(?, ?, to_tsquery(?, ?), ?)",
                             (config, document, config, query, options))[0][0]
            assert got == want, (config, document, query, options, got, want)
            checks += 1
    one = lambda sql: db.execute(sql)[0][0]
    # The two-argument form reads english; tags become spaces unless all is shown.
    assert one("SELECT ts_headline('The quick brown fox', to_tsquery('fox'))") == "The quick brown <b>fox</b>"
    assert one("SELECT ts_headline('english', '<p>The <b>fox</b> ran</p> far', to_tsquery('fox'))") == \
        " The  <b>fox</b>  ran  far"
    assert one("SELECT ts_headline('english', '<p>The <b>fox</b></p>', to_tsquery('fox'), 'HighlightAll=true')") == \
        "<p>The <b><b>fox</b></b></p>"
    assert one("SELECT ts_headline('english', 'The quick brown fox', to_tsquery('english', 'the'))") == \
        "The quick brown fox"
    assert one("SELECT ts_headline('english', '', to_tsquery('fox'))") == ""
    assert one("SELECT ts_headline('english', NULL, to_tsquery('fox'))") is None
    assert one("SELECT ts_headline('english', 'Rats &amp; foxes, http://x.org/fox.html', to_tsquery('fox'), "
               "'MaxWords=4, MinWords=2')") == "<b>foxes</b>, http://x.org"
    assert one("SELECT ts_headline('english', 'a fox', to_tsquery('fox'), 'MinWords=5, MaxWords=5, "
               "HighlightAll=yes')") == "a <b>fox</b>"
    for options, state in [("MinWords=5, MaxWords=5", "22023"), ("MinWords=0", "22023"), ("ShortWord=-1", "22023"),
                           ("MaxFragments=-1", "22023"), ("Foo=1", "22023"), ("MaxWords=abc", "22P02"),
                           ("MaxWords", "42601")]:
        raises(dsadb, db, "SELECT ts_headline('english', 'a fox', to_tsquery('fox'), '%s')" % options, state)
    return checks + 15


def main():
    dsadb = load(sys.argv[1])
    checks = postgres(dsadb)
    checks += rules(dsadb)
    checks += mysql(dsadb)
    checks += parser(dsadb)
    checks += headlines(dsadb)
    print("full-text search checks passed: %d (PostgreSQL 16 fixtures, rules, MATCH ... AGAINST, headlines)" % checks)


if __name__ == "__main__":
    main()
