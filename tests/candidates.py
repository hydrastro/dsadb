"""candidate_budget: every index source can be turned away without
changing an answer. Text (AND, OR, NOT, phrases, prefixes), ranges, IN
lists and the point index are compared with a copy that has no indexes,
with hybrid search off and on, before and after writes."""
import importlib.util
import random
import sys

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
checks = 0

SCHEMA = "CREATE TABLE docs (id INTEGER PRIMARY KEY, cents INTEGER, body TEXT, site TEXT)"
INDEXES = ["CREATE INDEX terms ON docs USING GIN (to_tsvector('simple', body))",
           "CREATE INDEX cents_ix ON docs (cents)",
           "CREATE INDEX sites ON docs USING rtree (ST_GeomFromText(site, 4326))"]
WORDS = ['red', 'blue', 'bike', 'car', 'road', 'fast', 'slow', 'city', 'river', 'rain',
         'bicycle', 'bike', 'bike', 'reader', 'red', 'cargo']
QUERIES = ['bike', 'red & bike', 'red | rain', '!bike', 'bike & !red', 'red <-> bike',
           'fast <2> road', 'bi:*', 're:* & !city', '(car | cargo) & !slow', 'river <-> rain | city',
           'nothing', '!(bike | red)']
SHAPES = [
    ("SELECT id FROM docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', ?) ORDER BY id",
     lambda q, r: (q,)),
    ("SELECT id FROM docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', ?)"
     " AND cents BETWEEN ? AND ? ORDER BY id", lambda q, r: (q, r[0], r[1])),
    ("SELECT id FROM docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', ?)"
     " AND cents BETWEEN ? AND ?"
     " AND ST_Within(ST_GeomFromText(site, 4326), ST_MakeEnvelope(10, 10, 40, 40, 4326)) ORDER BY id",
     lambda q, r: (q, r[0], r[1])),
    ("SELECT id FROM docs WHERE cents IN (?, ?, ?, ?)"
     " AND to_tsvector('simple', body) @@ to_tsquery('simple', ?) ORDER BY id",
     lambda q, r: (r[0], r[0] + 1, r[1], r[1] - 1, q)),
    ("SELECT id FROM docs WHERE cents BETWEEN ? AND ? ORDER BY id", lambda q, r: (r[0], r[1])),
    ("SELECT id FROM docs WHERE id IN (SELECT id FROM docs WHERE cents BETWEEN ? AND ?)"
     " AND to_tsvector('simple', body) @@ to_tsquery('simple', ?) ORDER BY id", lambda q, r: (r[0], r[1], q)),
    ("SELECT id FROM docs WHERE ST_Within(ST_GeomFromText(site, 4326), ST_MakeEnvelope(10, 10, 40, 40, 4326))"
     " AND cents >= ? ORDER BY id", lambda q, r: (r[0],)),
]


def check(got, want, label):
    global checks
    if got != want:
        raise AssertionError((label, got[:10], want[:10], len(got), len(want)))
    checks += 1


def rows(rng, n):
    out = []
    for i in range(1, n + 1):
        body = ' '.join(rng.choice(WORDS) for _ in range(rng.randint(1, 6)))
        site = None if i % 17 == 0 else 'POINT(%d %d)' % (rng.randint(0, 60), rng.randint(0, 60))
        out.append((i, rng.randint(0, 5000), body, site))
    return out


def load(db, data, indexed):
    db.execute(SCHEMA)
    if indexed:
        for statement in INDEXES:
            db.execute(statement)
    db.execute("BEGIN")
    for row in data:
        db.execute("INSERT INTO docs VALUES (?, ?, ?, ?)", row)
    db.execute("COMMIT")


def compare(db, plain, rng, label):
    ranges = [(0, 5000), (100, 160), (2500, 2600), (4990, 5000), (3000, 1000)]
    for shape, args in SHAPES:
        texts = QUERIES if 'to_tsquery' in shape else [None]
        for q in texts:
            for r in ranges:
                params = args(q, r)
                want = plain.execute(shape, params)
                for hybrid in ('off', 'on'):
                    db.execute("SET hybrid_search = " + hybrid)
                    for budget in (0, 1, 50, 2000000000):
                        db.execute("SET candidate_budget = %d" % budget)
                        got = db.execute(shape, params)
                        check(got, want, (label, shape[:60], q, r, hybrid, budget))
                        stats = db.search_stats
                        if budget in (0, 2000000000):
                            check(stats['budget_source'], None, (label, 'no source turned away', budget))
                        elif stats['budget_source'] is not None:
                            check(stats['budget_rows'] > budget, True, (label, 'reported rows', stats))


def reported():
    """The first source turned away is named, with its row count, and the
    statement still answers."""
    db = dsadb.connect()
    plain = dsadb.connect()
    data = [(i, i % 100, 'bike red' if i % 2 else 'bike', 'POINT(%d %d)' % (i % 50, i % 50)) for i in range(1, 2001)]
    load(db, data, True)
    load(plain, data, False)
    q = "SELECT id FROM docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', 'bike') ORDER BY id"
    check(db.execute(q), plain.execute(q), 'text within budget')
    check((db.search_stats['text_used'], db.search_stats['budget_source']), (True, None), 'text index used')
    db.execute("SET candidate_budget = 10")
    check(db.execute(q), plain.execute(q), 'text over budget')
    s = db.search_stats
    check((s['budget_source'], s['budget_rows'], s['text_used']), ('text', 2000, False), 'text reported')
    q = "SELECT id FROM docs WHERE cents BETWEEN 5 AND 60 ORDER BY id"
    check(db.execute(q), plain.execute(q), 'range over budget')
    check(db.search_stats['budget_source'], 'range', 'range reported')
    profile = db.execute("EXPLAIN ANALYZE " + q)[0]
    check((profile[15], profile[16], profile[19], profile[21], profile[22]), ('none', 0, 0, 'range', 1120),
          'EXPLAIN ANALYZE reports the range turned away')
    db.execute("SET candidate_budget = 5000")
    check(db.execute(q), plain.execute(q), 'range within budget')
    profile = db.execute("EXPLAIN ANALYZE " + q)[0]
    stats = db.search_stats
    check((profile[15], profile[16], profile[19], profile[21], profile[1]),
          ('range' if stats['range_used'] else 'none', stats['range_candidates'], stats['candidates'], 'none',
           len(plain.execute(q))),
          'EXPLAIN ANALYZE agrees with search_stats')
    narrow = "SELECT id FROM docs WHERE cents BETWEEN 5 AND 6 ORDER BY id"
    profile = db.execute("EXPLAIN ANALYZE " + narrow)[0]
    check((profile[15], profile[16], profile[19], profile[1]), ('range', 40, 40, 40), 'a narrow range is used')
    check(db.search_stats['budget_source'], None, 'nothing turned away')
    db.execute("SET candidate_budget = 1")
    db.execute("SET hybrid_search = on")
    q = ("SELECT id FROM docs WHERE ST_Within(ST_GeomFromText(site, 4326), ST_MakeEnvelope(0, 0, 10, 10, 4326))"
         " ORDER BY id")
    check(db.execute(q), plain.execute(q), 'point over budget')
    check(db.search_stats['spatial_used'], False, 'point turned away')
    # The rows of an IN (subquery) on the key meet the text postings.
    db.execute("SET candidate_budget = 0")
    q = ("SELECT id FROM docs WHERE id IN (SELECT id FROM docs WHERE cents < 900)"
         " AND to_tsvector('simple', body) @@ to_tsquery('simple', 'river <-> rain') ORDER BY id")
    db.execute("SET hybrid_search = off")
    check(db.execute(q), plain.execute(q), 'subquery without text')
    check(db.search_stats['text_used'], False, 'text left alone when off')
    db.execute("SET hybrid_search = on")
    want = plain.execute(q)
    check(db.execute(q), want, 'subquery with text')
    s = db.search_stats
    check((s['text_used'], s['candidates'] >= len(want), s['candidates'] < s['text_candidates'] + 1),
          (True, True, True), 'subquery list narrowed by text')
    profile = db.execute("EXPLAIN ANALYZE " + q)[0]
    check((profile[13], profile[15]), ('row slots', 'text'), 'subquery plan shows text')
    try:
        db.execute("SET candidate_budget = -1")
    except dsadb.Error:
        pass
    else:
        raise AssertionError('negative budget accepted')
    db.close()
    plain.close()


def randomized(seed):
    rng = random.Random(seed)
    data = rows(rng, 3000)
    db = dsadb.connect()
    plain = dsadb.connect()
    load(db, data, True)
    load(plain, data, False)
    compare(db, plain, rng, 'loaded')
    # Writes after the indexes were built: updates, deletes, inserts, and a
    # transaction's own uncommitted rows.
    for target in (db, plain):
        target.execute("UPDATE docs SET body = 'red bike fast road', cents = 150 WHERE id % 7 = 0")
        target.execute("DELETE FROM docs WHERE id % 11 = 0")
        target.execute("INSERT INTO docs VALUES (5001, 120, 'reader bicycle', 'POINT(20 20)')")
        target.execute("BEGIN")
        target.execute("UPDATE docs SET site = 'POINT(30 30)', body = 'cargo river rain' WHERE id % 13 = 0")
    compare(db, plain, rng, 'in transaction')
    for target in (db, plain):
        target.execute("ROLLBACK")
    compare(db, plain, rng, 'rolled back')
    db.close()
    plain.close()


reported()
randomized(2026)
print("candidate budget: %d checks passed" % checks)
