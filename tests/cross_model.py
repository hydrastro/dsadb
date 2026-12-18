#!/usr/bin/env python3
"""The cross-model query: one SQL statement over every model, under one
snapshot, checked against a model in Python and timed.

"Which places, described as serving coffee, within a radius of a point,
did the people I reach in one or two follows visit, as the visits stood
at a past moment; how many such visits each, ranked by how close the
place's embedding is to a query vector?"

  full text   to_tsvector(...) @@ to_tsquery(...) over a GIN index
  location    ST_DWithin over points
  graph       GRAPH_TABLE MATCH ANY -[follows]->{1,2} over a property graph
  vector      embedding <-> query, top k
  history     visits FOR SYSTEM_TIME AS OF a moment between two waves of
              writes (deletes and moves after it must not show)
  aggregates  COUNT and MIN per place, ORDER BY, LIMIT

Each part also runs alone, so the report shows what each engine costs
inside the whole. The statement reads every model under one snapshot.

Usage: cross_model.py DSADB_MODULE.so [SCALE] [--report]
"""
import importlib.util
import math
import random
import statistics
import sys
import time

CHECKS = [0]
CENTER = (12.49, 41.90)
RADIUS = 0.05
QUERY_VEC = [0.3, -0.2, 0.5, 0.1]
WORDS = ["coffee", "tea", "pastry", "books", "garden", "music", "wine", "pizza"]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, what):
    CHECKS[0] += 1
    assert got == want, (what, got[:5] if isinstance(got, list) else got, want[:5] if isinstance(want, list) else want)


def vec_text(v):
    return "[" + ",".join(repr(x) for x in v) + "]"


def build(db, rng, scale):
    people = 200 * scale
    places = 400 * scale
    db.execute("CREATE TABLE person (id INTEGER PRIMARY KEY, name TEXT)")
    db.execute("CREATE TABLE follows (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER)")
    db.execute("CREATE TABLE place (id INTEGER PRIMARY KEY, name TEXT, body TEXT, at GEOMETRY, emb VECTOR(4))")
    db.execute("CREATE INDEX place_terms ON place USING gin (to_tsvector('english', body))")
    db.execute("""CREATE TABLE visit (id INTEGER PRIMARY KEY, person INTEGER, place INTEGER,
                    sys_start TIMESTAMP(6) GENERATED ALWAYS AS ROW START,
                    sys_end TIMESTAMP(6) GENERATED ALWAYS AS ROW END,
                    PERIOD FOR SYSTEM_TIME (sys_start, sys_end)) WITH SYSTEM VERSIONING""")
    db.execute("CREATE INDEX visit_place ON visit (place)")
    db.execute("""CREATE PROPERTY GRAPH social
        VERTEX TABLES (person KEY (id) LABEL person)
        EDGE TABLES (follows KEY (id) SOURCE KEY (a) REFERENCES person (id)
                     DESTINATION KEY (b) REFERENCES person (id) LABEL follows)""")
    model = {"follows": {}, "place": {}, "visit": {}}
    db.execute("BEGIN")
    for p in range(1, people + 1):
        db.execute("INSERT INTO person VALUES (?, ?)", (p, "p%d" % p))
    eid = 0
    for p in range(1, people + 1):
        for q in rng.sample(range(1, people + 1), 3):
            eid += 1
            db.execute("INSERT INTO follows VALUES (?, ?, ?)", (eid, p, q))
            model["follows"].setdefault(p, set()).add(q)
    for i in range(1, places + 1):
        words = rng.sample(WORDS, 2)
        x = CENTER[0] + rng.uniform(-0.15, 0.15)
        y = CENTER[1] + rng.uniform(-0.15, 0.15)
        emb = [round(rng.uniform(-1, 1), 3) for _ in range(4)]
        db.execute("INSERT INTO place VALUES (?, ?, ?, ST_GeomFromText(?), CAST(? AS VECTOR(4)))",
                   (i, "place%d" % i, "We serve %s and %s." % tuple(words), "POINT(%r %r)" % (x, y), vec_text(emb)))
        model["place"][i] = (set(words), (x, y), emb)
    vid = 0
    for _ in range(8 * people):
        vid += 1
        v = (rng.randint(1, people), rng.randint(1, places))
        db.execute("INSERT INTO visit (id, person, place) VALUES (?, ?, ?)", (vid, v[0], v[1]))
        model["visit"][vid] = v
    db.execute("COMMIT")
    moment = db.execute("SELECT CURRENT_TIMESTAMP(6)")[0][0]
    time.sleep(0.01)
    # A second wave after the moment: deletes, moves and new visits.
    past = dict(model["visit"])
    db.execute("BEGIN")
    for vid_ in rng.sample(sorted(model["visit"]), len(model["visit"]) // 4):
        if rng.random() < 0.5:
            db.execute("DELETE FROM visit WHERE id = ?", (vid_,))
            del model["visit"][vid_]
        else:
            place = rng.randint(1, places)
            db.execute("UPDATE visit SET place = ? WHERE id = ?", (place, vid_))
            model["visit"][vid_] = (model["visit"][vid_][0], place)
    for _ in range(people):
        vid += 1
        v = (rng.randint(1, people), rng.randint(1, places))
        db.execute("INSERT INTO visit (id, person, place) VALUES (?, ?, ?)", (vid, v[0], v[1]))
        model["visit"][vid] = v
    db.execute("COMMIT")
    model["past"] = past
    return model, moment


def reach(model, start):
    out, frontier = set(), {start}
    for _ in range(2):
        nxt = set()
        for p in frontier:
            nxt |= model["follows"].get(p, set())
        out |= nxt
        frontier = nxt
    return out


def expected(model, start, word, limit):
    friends = reach(model, start)
    near = {}
    for i, (words, (x, y), emb) in model["place"].items():
        if word in words and math.hypot(x - CENTER[0], y - CENTER[1]) <= RADIUS:
            near[i] = math.sqrt(sum((a - b) ** 2 for a, b in zip(emb, QUERY_VEC)))
    counts = {}
    for person, place in model["past"].values():
        if person in friends and place in near:
            counts[place] = counts.get(place, 0) + 1
    rows = sorted(((p, "place%d" % p, c, near[p]) for p, c in counts.items()), key=lambda r: (r[3], r[0]))
    return [(p, n, c) for p, n, c, _ in rows[:limit]]


PARTS = {
    "graph": ("SELECT count(*) FROM GRAPH_TABLE(social MATCH ANY (a IS person WHERE a.id = ?)"
              "-[e IS follows]->{1,2}(b IS person) COLUMNS (b.id AS f)) g", lambda s, w, m: (s,)),
    "text": ("SELECT count(*) FROM place WHERE to_tsvector('english', body) @@ to_tsquery('english', ?)",
             lambda s, w, m: (w,)),
    "location": ("SELECT count(*) FROM place WHERE ST_DWithin(at, ST_GeomFromText(?), ?)",
                 lambda s, w, m: ("POINT(%r %r)" % CENTER, RADIUS)),
    "vector": ("SELECT id FROM place ORDER BY emb <-> CAST(? AS VECTOR(4)), id LIMIT 10",
               lambda s, w, m: (vec_text(QUERY_VEC),)),
    "history": ("SELECT count(*) FROM visit FOR SYSTEM_TIME AS OF CAST(? AS TIMESTAMP(6))",
                lambda s, w, m: (m,)),
}

QUERY = """
WITH friends AS (
  SELECT DISTINCT f FROM GRAPH_TABLE(social MATCH ANY (a IS person WHERE a.id = ?)
                                     -[e IS follows]->{1,2}(b IS person) COLUMNS (b.id AS f)) g
), candidates AS (
  SELECT id, name, emb <-> CAST(? AS VECTOR(4)) AS dist FROM place
  WHERE to_tsvector('english', body) @@ to_tsquery('english', ?)
    AND ST_DWithin(at, ST_GeomFromText(?), ?)
)
SELECT c.id, c.name, count(*) AS visits
FROM candidates c
JOIN visit FOR SYSTEM_TIME AS OF CAST(? AS TIMESTAMP(6)) v ON v.place = c.id
JOIN friends ON friends.f = v.person
GROUP BY c.id, c.name, c.dist
ORDER BY c.dist, c.id
LIMIT ?
"""


def params(start, word, moment, limit):
    return (start, vec_text(QUERY_VEC), word, "POINT(%r %r)" % CENTER, RADIUS, moment, limit)


def timed(db, sql, args, n=9):
    db.execute(sql, args)
    ts = []
    for _ in range(n):
        t = time.perf_counter()
        db.execute(sql, args)
        ts.append(time.perf_counter() - t)
    return statistics.median(ts) * 1000


def main():
    dsadb = load(sys.argv[1])
    scale = int(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2].isdigit() else 1
    report = "--report" in sys.argv
    rng = random.Random(11)
    db = dsadb.connect(memory_limit=1 << 30)
    model, moment = build(db, rng, scale)
    for start in (1, 2, 17, 40):
        for word in ("coffee", "wine"):
            for limit in (5, 50):
                got = db.execute(QUERY, params(start, word, moment, limit))
                check([tuple(r) for r in got], expected(model, start, word, limit), (start, word, limit))
    if report:
        print("| part | alone |")
        print("| --- | --- |")
        for name, (sql, args) in PARTS.items():
            print("| %s | %.2f ms |" % (name, timed(db, sql, args(1, "coffee", moment))))
        print("| the whole query | %.2f ms |" % timed(db, QUERY, params(1, "coffee", moment, 10)))
        db.execute("SET cost_probe = %d" % (1 << 30))
        print("| ... with keyed joins priced out (cost_probe at its maximum) | %.2f ms |"
              % timed(db, QUERY, params(1, "coffee", moment, 10)))
        db.execute("RESET cost_probe")
        db.execute("CREATE INDEX place_at ON place USING rtree (at)")
        db.execute("SET hybrid_search = off")
        print("| ... with an R-tree on the points, hybrid_search off | %.2f ms |"
              % timed(db, QUERY, params(1, "coffee", moment, 10)))
        db.execute("SET hybrid_search = on")
        print("| ... with an R-tree on the points, hybrid_search on | %.2f ms |"
              % timed(db, QUERY, params(1, "coffee", moment, 10)))
        check([tuple(r) for r in db.execute(QUERY, params(1, "coffee", moment, 50))],
              expected(model, 1, "coffee", 50), "with both indexes")
        print(db.execute("EXPLAIN " + QUERY, params(1, "coffee", moment, 10))[0][0][:2000])
    print("cross-model: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
