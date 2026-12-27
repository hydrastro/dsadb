"""Aggregates over a quantified edge's group in GRAPH_TABLE's COLUMNS:
COUNT, SUM, AVG, MIN, MAX, LISTAGG, STRING_AGG and ARRAY_AGG over the edges
each path takes, in path order. Every path is a row, so parallel edges
give paths that differ only in their edges, and ARRAY_AGG(e.id) tells
them apart. The bag of (start, end, edges, aggregates) must equal a
brute-force walk enumerator's, for each direction, over random
multigraphs with cycles, self-loops, parallel and dangling edges and
NULL properties; while the edges change between executions of the same
prepared statements, inside transactions that roll back, and under a
row policy that hides edges. Several edge patterns aggregate each its
own. A path variable, MATCH p = ..., gives each path's keys in order
(ELEMENTS, NODES, EDGES) and its length. And the errors.

Usage: graph_edge_groups.py DSADB_PYTHON_MODULE
"""
import collections
import decimal
import importlib.util
import random
import sys

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
CHECKS = [0]

GRAPH = ("CREATE PROPERTY GRAPH net VERTEX TABLES (city KEY (id) LABEL place PROPERTIES (kind)) "
         "EDGE TABLES (road KEY (id) SOURCE KEY (a) REFERENCES city (id) "
         "DESTINATION KEY (b) REFERENCES city (id) LABEL road PROPERTIES (km, tag, fee))")


def check(got, want, context):
    """Lists as bags: the rows in any order, each as often."""
    CHECKS[0] += 1
    if isinstance(got, list) and isinstance(want, list):
        g, w = collections.Counter(got), collections.Counter(want)
        if g != w:
            raise AssertionError((context, sorted((g - w).items(), key=repr)[:5],
                                  sorted((w - g).items(), key=repr)[:5]))
    elif got != want:
        raise AssertionError((context, got, want))


def steps(edges, arrow):
    """(from, to, edge) for each way an edge may be taken."""
    out = []
    for e, (a, b, km, tag, fee) in edges.items():
        if a is None or b is None:
            continue
        if arrow in ('->', '-'):
            out.append((a, b, e))
        if arrow == '<-' or (arrow == '-' and a != b):
            out.append((b, a, e))
    return out


def walks(vertices, edges, arrow, lo, hi):
    """Every walk of lo..hi steps between vertices of the table, as
    (start, end, edge ids in path order)."""
    by_from = collections.defaultdict(list)
    for a, b, e in steps(edges, arrow):
        if a in vertices and b in vertices:
            by_from[a].append((b, e))
    out = []
    frontier = [(v, v, ()) for v in vertices]
    for length in range(1, hi + 1):
        nxt = []
        for s, v, route in frontier:
            for w, e in by_from.get(v, ()):
                nxt.append((s, w, route + (e,)))
        frontier = nxt
        if length >= lo:
            out.extend(frontier)
    return out


def total(values):
    present = [v for v in values if v is not None]
    return sum(present) if present else None


def row_model(s, t, route, edges):
    kms = [edges[e][2] for e in route]
    tags = [edges[e][3] for e in route]
    fees = [edges[e][4] for e in route]
    km = [k for k in kms if k is not None]
    tg = [x for x in tags if x is not None]
    fee = [f for f in fees if f is not None]
    return (s, t, tuple(route), len(route), total(kms), min(km) if km else None, max(km) if km else None,
            ','.join(str(e) for e in route), '/'.join(tg) if tg else None,
            None if not fee else (sum(fee) / len(fee)).quantize(decimal.Decimal('0.0001')),
            len(km), tuple(kms))


def query(arrow, lo, hi):
    q = '{%d}' % lo if lo == hi else '{%d,%d}' % (lo, hi)
    edge = {'->': "-[r IS road]->", '<-': "<-[r IS road]-", '-': "-[r IS road]-"}[arrow]
    return ("SELECT * FROM GRAPH_TABLE (net MATCH (x IS place)%s%s(y IS place) COLUMNS ("
            "x.id AS s, y.id AS t, ARRAY_AGG(r.id) AS route, COUNT(r.id) AS hops, SUM(r.km) AS km, "
            "MIN(r.km) AS low, MAX(r.km) AS high, LISTAGG(r.id, ',') AS path, STRING_AGG(r.tag, '/') AS tags, "
            "AVG(r.fee) AS fee, COUNT(r.km) AS measured, ARRAY_AGG(r.km) AS kms)) g" % (edge, q))


def got_rows(db, sql):
    out = []
    for row in db.execute(sql):
        s, t, route, hops, km, low, high, path, tags, fee, measured, kms = row
        out.append((s, t, tuple(route), hops, km, low, high, path, tags,
                    None if fee is None else decimal.Decimal(str(fee)).quantize(decimal.Decimal('0.0001')),
                    measured, tuple(kms)))
    return out


def compare(db, vertices, edges, context, shapes=((1, 1), (1, 3), (2, 3), (3, 3))):
    for lo, hi in shapes:
        for arrow in ('->', '<-', '-'):
            want = [row_model(s, t, route, edges) for s, t, route in walks(vertices, edges, arrow, lo, hi)]
            check(got_rows(db, query(arrow, lo, hi)), want, (context, arrow, lo, hi))


def edit(db, vertices, edges, rng, next_id):
    top = max(list(vertices) + [3]) + 2
    end = lambda: None if rng.random() < 0.05 else rng.randint(1, top)
    km = lambda: None if rng.random() < 0.2 else rng.randint(1, 20)
    tag = lambda: None if rng.random() < 0.2 else rng.choice(['a', 'b', 'cd', ''])
    fee = lambda: None if rng.random() < 0.2 else decimal.Decimal(rng.randint(0, 999)) / 100
    lit = lambda v: 'NULL' if v is None else ("'%s'" % v if isinstance(v, str) else str(v))
    r = rng.random()
    if r < 0.4 or not edges:
        e = next_id[0]
        next_id[0] += 1
        edges[e] = (end(), end(), km(), tag(), fee())
        db.execute("INSERT INTO road VALUES (%d, %s)" % (e, ', '.join(lit(x) for x in edges[e])))
    elif r < 0.6:
        e = rng.choice(sorted(edges))
        db.execute("DELETE FROM road WHERE id = %d" % e)
        del edges[e]
    elif r < 0.85:
        e = rng.choice(sorted(edges))
        a, b, k, t, f = edges[e]
        which = rng.randint(0, 4)
        if which == 0:
            a = end()
        elif which == 1:
            b = end()
        elif which == 2:
            k = km()
        elif which == 3:
            t = tag()
        else:
            f = fee()
        edges[e] = (a, b, k, t, f)
        db.execute("UPDATE road SET a = %s, b = %s, km = %s, tag = %s, fee = %s WHERE id = %d"
                   % (lit(a), lit(b), lit(k), lit(t), lit(f), e))
    else:
        v = rng.randint(1, top)
        if v in vertices:
            db.execute("DELETE FROM city WHERE id = %d" % v)
            vertices.discard(v)
        else:
            db.execute("INSERT INTO city VALUES (%d, %d)" % (v, v % 3))
            vertices.add(v)


def random_graphs():
    rng = random.Random(1709)
    for trial in range(16):
        with dsadb.connect() as db:
            db.execute("CREATE TABLE city (id INTEGER PRIMARY KEY, kind INTEGER)")
            db.execute("CREATE TABLE road (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, km INTEGER, tag TEXT, "
                       "fee DECIMAL(6,2))")
            db.execute(GRAPH)
            vertices = set(range(1, rng.randint(3, 7)))
            for v in vertices:
                db.execute("INSERT INTO city VALUES (%d, %d)" % (v, v % 3))
            edges = {}
            next_id = [100]
            for _ in range(rng.randint(2, 9)):
                edit(db, vertices, edges, rng, next_id)
            compare(db, vertices, edges, ('start', trial))
            # The same statements, prepared once, while the edges change.
            for round_ in range(10):
                for _ in range(rng.randint(1, 4)):
                    edit(db, vertices, edges, rng, next_id)
                compare(db, vertices, edges, ('edited', trial, round_), shapes=((1, 2), (2, 3)))
            db.execute("BEGIN")
            saved = (set(vertices), dict(edges))
            for _ in range(rng.randint(1, 5)):
                edit(db, vertices, edges, rng, next_id)
            compare(db, vertices, edges, ('inside', trial), shapes=((1, 3),))
            db.execute("ROLLBACK")
            vertices, edges = saved
            compare(db, vertices, edges, ('rolled back', trial), shapes=((1, 3),))
            # A policy hides the roads of one tag from a role: no path takes them.
            for sql in ("CREATE ROLE walker", "GRANT SELECT ON city TO walker", "GRANT SELECT ON road TO walker",
                        "ALTER TABLE road ENABLE ROW LEVEL SECURITY",
                        "CREATE POLICY open_roads ON road USING (tag IS NULL OR tag <> 'a')",
                        "SET SESSION AUTHORIZATION walker"):
                db.execute(sql)
            seen = {e: v for e, v in edges.items() if v[3] != 'a'}
            compare(db, vertices, seen, ('policy', trial), shapes=((1, 2), (2, 3)))


def several_patterns():
    """(x)-[r]->(m)-[q]->{1,2}(y): r one edge, q a group of its own."""
    rng = random.Random(77)
    for trial in range(5):
        with dsadb.connect() as db:
            db.execute("CREATE TABLE city (id INTEGER PRIMARY KEY, kind INTEGER)")
            db.execute("CREATE TABLE road (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, km INTEGER, tag TEXT, "
                       "fee DECIMAL(6,2))")
            db.execute(GRAPH)
            vertices = set(range(1, 6))
            for v in vertices:
                db.execute("INSERT INTO city VALUES (%d, %d)" % (v, v % 3))
            edges = {}
            next_id = [100]
            for _ in range(rng.randint(4, 10)):
                edit(db, vertices, edges, rng, next_id)
            sql = ("SELECT * FROM GRAPH_TABLE (net MATCH (x IS place)-[r IS road]->(m IS place)"
                   "-[q IS road]->{1,2}(y IS place) COLUMNS (x.id AS s, r.id AS first, m.id AS mid, "
                   "ARRAY_AGG(q.id) AS rest, SUM(q.km) AS km, COUNT(r.id) AS one, y.id AS t)) g")
            for round_ in range(4):
                want = []
                for s, m, (e,) in walks(vertices, edges, '->', 1, 1):
                    for m2, t, route in walks(vertices, edges, '->', 1, 2):
                        if m2 == m:
                            want.append((s, e, m, route, total([edges[q][2] for q in route]), 1, t))
                got = [(s, f, mid, tuple(rest), km, one, t) for s, f, mid, rest, km, one, t in db.execute(sql)]
                check(got, want, ('several', trial, round_))
                for _ in range(3):
                    edit(db, vertices, edges, rng, next_id)


def path_variables():
    """MATCH p = ...: ELEMENTS(p) (or p), NODES(p), EDGES(p) and
    PATH_LENGTH(p) per path, the vertices between steps included, in
    path order, against the enumerator, while the edges change."""
    rng = random.Random(311)
    j = lambda keys: '[' + ','.join(str(k) for k in keys) + ']'
    for trial in range(8):
        with dsadb.connect() as db:
            db.execute("CREATE TABLE city (id INTEGER PRIMARY KEY, kind INTEGER)")
            db.execute("CREATE TABLE road (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, km INTEGER, tag TEXT, "
                       "fee DECIMAL(6,2))")
            db.execute(GRAPH)
            vertices = set(range(1, rng.randint(3, 7)))
            for v in vertices:
                db.execute("INSERT INTO city VALUES (%d, %d)" % (v, v % 3))
            edges = {}
            next_id = [100]
            for _ in range(rng.randint(2, 9)):
                edit(db, vertices, edges, rng, next_id)
            for round_ in range(4):
                for arrow, lo, hi in (('->', 1, 3), ('<-', 2, 3), ('-', 1, 2)):
                    sql = ("SELECT * FROM GRAPH_TABLE (net MATCH p = (x IS place)%s{%d,%d}(y IS place) COLUMNS ("
                           "p AS path, NODES(p) AS nodes, EDGES(p) AS edges, PATH_LENGTH(p) AS n, "
                           "ARRAY_AGG(r.id) AS route)) g" % ({'->': "-[r IS road]->", '<-': "<-[r IS road]-",
                                                             '-': "-[r IS road]-"}[arrow], lo, hi))
                    by_from = collections.defaultdict(list)
                    for a, b, e in steps(edges, arrow):
                        if a in vertices and b in vertices:
                            by_from[a].append((b, e))
                    want, frontier = [], [((v,), ()) for v in vertices]
                    for length in range(1, hi + 1):
                        frontier = [(ns + (w,), es + (e,)) for ns, es in frontier for w, e in by_from[ns[-1]]]
                        if length >= lo:
                            for ns, es in frontier:
                                elements = [ns[0]]
                                for e, w in zip(es, ns[1:]):
                                    elements += [e, w]
                                want.append((j(elements), j(ns), j(es), len(es), es))
                    got = [(path, nodes, edges_, n, tuple(route)) for path, nodes, edges_, n, route in db.execute(sql)]
                    check(got, want, ('path variable', trial, round_, arrow))
                for _ in range(3):
                    edit(db, vertices, edges, rng, next_id)


def errors():
    with dsadb.connect() as db:
        db.execute("CREATE TABLE city (id INTEGER PRIMARY KEY, kind INTEGER)")
        db.execute("CREATE TABLE road (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, km INTEGER, tag TEXT, "
                   "fee DECIMAL(6,2))")
        db.execute(GRAPH)
        for sql, state in (
                ("SELECT * FROM GRAPH_TABLE (net MATCH (x IS place)-[r IS road]->{1,2}(y IS place) "
                 "COLUMNS (SUM(x.kind) AS n)) g", '0A000'),
                ("SELECT * FROM GRAPH_TABLE (net MATCH ANY (x IS place)-[r IS road]->{1,}(y IS place) "
                 "COLUMNS (x.id AS s, COUNT(r.id) AS n)) g", '0A000'),
                ("SELECT * FROM GRAPH_TABLE (net MATCH (x IS place)-[r IS road]->{1,2}(y IS place) "
                 "COLUMNS (r.id AS n)) g", '0A000'),
                ("SELECT * FROM GRAPH_TABLE (net MATCH (x IS place)-[r IS road]->{1,2}(y IS place) "
                 "COLUMNS (STRING_AGG(r.tag) AS n)) g", None),
                ("SELECT * FROM GRAPH_TABLE (net MATCH (x IS place)-[r IS road]->{1,2}(y IS place) "
                 "COLUMNS (SUM(r.missing) AS n)) g", None),
                ("SELECT * FROM GRAPH_TABLE (net MATCH p = (x IS place)-[r IS road]->{1,2}(y IS place) "
                 "COLUMNS (NODES(q) AS n)) g", '42703'),
                ("SELECT * FROM GRAPH_TABLE (net MATCH p = ANY (x IS place)-[r IS road]->{1,}(y IS place) "
                 "COLUMNS (p AS n)) g", '0A000')):
            try:
                db.execute(sql)
            except dsadb.Error as e:
                if state:
                    check(e.sqlstate, state, sql)
                CHECKS[0] += 1
            else:
                raise AssertionError(("no error", sql))
        # Bounded, MATCH ANY keeps one path of each pair of ends, its group
        # read as any path's.
        db.execute("INSERT INTO city VALUES (7, 0), (8, 0), (9, 0)")
        db.execute("INSERT INTO road VALUES (70, 7, 8, 1, 'a', 1.0), (71, 8, 9, 1, 'b', 1.0), (72, 7, 9, 5, 'c', 1.0)")
        got = db.execute("SELECT * FROM GRAPH_TABLE (net MATCH ANY SHORTEST p = (x IS place WHERE x.id = 7)"
                         "-[r IS road]->{1,2}(y IS place) COLUMNS (y.id AS t, COUNT(r.id) AS n, SUM(r.km) AS km, "
                         "p AS path)) g ORDER BY 1")
        check([tuple(r[:3]) for r in got], [(8, 1, 1), (9, 1, 5)], 'any shortest: one path of each pair')
        got = db.execute("SELECT * FROM GRAPH_TABLE (net MATCH ALL (x IS place WHERE x.id = 7)"
                         "-[r IS road]->{1,2}(y IS place WHERE y.id = 9) "
                         "COLUMNS (COUNT(r.id) AS n, SUM(r.km) AS km)) g")
        check(sorted(tuple(r) for r in got), [(1, 5), (2, 2)], 'all: every path of the pair')
        db.execute("DELETE FROM road WHERE id >= 70")
        db.execute("DELETE FROM city WHERE id >= 7")
        # A group of one: an edge pattern without a quantifier.
        db.execute("INSERT INTO city VALUES (1, 0), (2, 0)")
        db.execute("INSERT INTO road VALUES (10, 1, 2, 4, 't', 1.25)")
        check([(tuple(route), km) for route, km in db.execute(
            "SELECT * FROM GRAPH_TABLE (net MATCH (x IS place)-[r IS road]->(y IS place) "
            "COLUMNS (ARRAY_AGG(r.id) AS route, SUM(r.km) AS km)) g")], [((10,), 4)], 'one edge')


random_graphs()
several_patterns()
path_variables()
errors()
print("graph edge groups: %d checks passed" % CHECKS[0])
