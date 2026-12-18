"""Quantified GRAPH_TABLE edges, -[e IS l]->{m,n}: every walk of m to n
edges, one row each, against an independent walk counter. Random
multigraphs with cycles, self-loops and parallel edges; row policies that
hide vertices and edges anywhere on a path; privileges; prepared
statements across writes; and the errors."""
import collections
import importlib.util
import random
import sys

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
checks = 0

GRAPH = """CREATE PROPERTY GRAPH net
    VERTEX TABLES (city KEY (id) LABEL place PROPERTIES (name))
    EDGE TABLES (road KEY (id) SOURCE KEY (a) REFERENCES city (id)
                 DESTINATION KEY (b) REFERENCES city (id) LABEL road)"""


def pattern(m, n, columns="x.id AS s, y.id AS t"):
    q = '{%d}' % m if m == n else '{%d,%d}' % (m, n)
    return ("SELECT s, t FROM GRAPH_TABLE(net MATCH (x IS place)-[r IS road]->%s(y IS place) "
            "COLUMNS (%s)) g ORDER BY s, t" % (q, columns))


def walks(vertices, edges, m, n):
    """(s, t) once per walk of m..n edges whose every vertex and edge is visible."""
    out = collections.Counter()
    by_source = collections.defaultdict(list)
    for e, a, b in edges:
        if a in vertices and b in vertices:
            by_source[a].append(b)
    frontier = collections.Counter({(v, v): 1 for v in vertices})
    for hop in range(1, n + 1):
        nxt = collections.Counter()
        for (s, v), count in frontier.items():
            for w in by_source.get(v, ()):
                nxt[(s, w)] += count
        frontier = nxt
        if hop >= m:
            out.update(frontier)
    return sorted(pair for pair, count in out.items() for _ in range(count))


def reach_pattern(prefix, m, n, columns="x.id AS s, y.id AS t"):
    if n is None:
        q = '{%d,}' % m
    else:
        q = '{%d}' % m if m == n else '{%d,%d}' % (m, n)
    return ("SELECT s, t FROM GRAPH_TABLE(net MATCH %s (x IS place)-[r IS road]->%s(y IS place) "
            "COLUMNS (%s)) g ORDER BY s, t" % (prefix, q, columns))


def reachable(vertices, edges, m, n):
    """(s, t) once when some walk of m..n edges (n None: m or more) joins them."""
    by_source = collections.defaultdict(set)
    for e, a, b in edges:
        if a in vertices and b in vertices:
            by_source[a].add(b)
    cap = m if n is None else n
    out = set()
    for s in vertices:
        seen = set()
        frontier = {(s, 0)}
        while frontier:
            nxt = set()
            for v, d in frontier:
                for w in by_source.get(v, ()):
                    state = (w, min(d + 1, cap) if n is None else d + 1)
                    if n is not None and state[1] > n:
                        continue
                    if state not in seen:
                        seen.add(state)
                        nxt.add(state)
            frontier = nxt
        out.update((s, w) for w, d in seen if d >= m)
    return sorted(out)


def check(got, want, label):
    global checks
    if got != want:
        raise AssertionError((label, got[:12], want[:12], len(got), len(want)))
    checks += 1


def failure(db, sql, state):
    global checks
    try:
        db.execute(sql)
    except dsadb.Error as e:
        assert e.sqlstate == state, (sql, e.sqlstate, e)
        checks += 1
        return
    raise AssertionError('accepted: ' + sql)


def build(db, vertices, edges):
    db.execute("CREATE TABLE city (id INTEGER PRIMARY KEY, name TEXT)")
    db.execute("CREATE TABLE road (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER)")
    for v in vertices:
        db.execute("INSERT INTO city VALUES (?, ?)", (v, 'c%d' % v))
    for e in edges:
        db.execute("INSERT INTO road VALUES (?, ?, ?)", e)
    db.execute(GRAPH)


def randomized(seed):
    rng = random.Random(seed)
    for trial in range(12):
        nv = rng.randint(1, 9)
        vertices = set(range(1, nv + 1))
        edges = []
        for e in range(rng.randint(0, 18)):
            a = rng.randint(1, nv + 1)   # nv + 1 is a dangling endpoint
            b = rng.randint(1, nv + 1) if rng.random() < 0.8 else a
            edges.append((100 + e, a, b))
        with dsadb.connect() as db:
            build(db, vertices, edges)
            for m, n in ((1, 1), (1, 2), (2, 2), (1, 3), (2, 4), (3, 3)):
                check(db.execute(pattern(m, n)), walks(vertices, edges, m, n), (seed, trial, m, n))
            for m, n in ((1, 1), (1, 3), (2, 2), (1, None), (2, None), (3, 5), (5, None), (12, 40)):
                for prefix in ('ANY', 'ANY SHORTEST'):
                    check(db.execute(reach_pattern(prefix, m, n)), reachable(vertices, edges, m, n),
                          (seed, trial, prefix, m, n))
                    if n is not None and n <= 4:
                        check(db.execute(reach_pattern(prefix, m, n)),
                              sorted(set(walks(vertices, edges, m, n))), (seed, trial, 'pairs of walks', m, n))
            # A prepared statement sees later writes.
            stmt = pattern(1, 3)
            db.execute(stmt)
            extra = (900, rng.randint(1, nv), rng.randint(1, nv))
            db.execute("INSERT INTO road VALUES (?, ?, ?)", extra)
            check(db.execute(stmt), walks(vertices, edges + [extra], 1, 3), (seed, trial, 'after insert'))
            db.execute("BEGIN")
            db.execute("DELETE FROM city WHERE id = 1")
            check(db.execute(stmt), walks(vertices - {1}, edges + [extra], 1, 3), (seed, trial, 'own delete'))
            db.execute("ROLLBACK")
            check(db.execute(stmt), walks(vertices, edges + [extra], 1, 3), (seed, trial, 'rolled back'))


def eight_hops():
    vertices = set(range(1, 10))
    edges = [(100 + i, i, i + 1) for i in range(1, 9)]
    with dsadb.connect() as db:
        build(db, vertices, edges)
        check(db.execute(pattern(8, 8)), [(1, 9)], 'eight hops')
        check(db.execute(pattern(1, 8)), walks(vertices, edges, 1, 8), 'one to eight')


def policies():
    vertices = set(range(1, 7))
    edges = [(10, 1, 2), (11, 2, 3), (12, 3, 4), (13, 1, 3), (14, 2, 3), (15, 4, 5), (16, 5, 6), (17, 3, 3)]
    with dsadb.connect() as db:
        build(db, vertices, edges)
        db.execute("CREATE ROLE reader")
        for sql in ("GRANT SELECT ON city TO reader", "GRANT SELECT ON road TO reader",
                    "ALTER TABLE city ENABLE ROW LEVEL SECURITY", "ALTER TABLE road ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY city_public ON city USING (id <> 3)",
                    "CREATE POLICY road_public ON road USING (id <> 15)"):
            db.execute(sql)
        db.execute("SET SESSION AUTHORIZATION reader")
        # City 3 hidden: no walk passes through it, as start, middle or end.
        visible = [e for e in edges if e[0] != 15]
        check(db.execute(pattern(1, 4)), walks(vertices - {3}, visible, 1, 4), 'hidden vertex and edge')
        check(db.execute(reach_pattern('ANY', 1, None)), reachable(vertices - {3}, visible, 1, None),
              'reach around hidden vertex and edge')
        check(db.execute(pattern(1, 2, "x.name AS s, y.name AS t")),
              sorted(('c%d' % s, 'c%d' % t) for s, t in walks(vertices - {3}, visible, 1, 2)), 'properties')
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        check(db.execute(pattern(1, 4)), walks(vertices, edges, 1, 4), 'owner sees all')
        db.execute("REVOKE SELECT ON road FROM reader")
        db.execute("SET SESSION AUTHORIZATION reader")
        failure(db, pattern(1, 2), '42501')
        db.execute("SET SESSION AUTHORIZATION DEFAULT")


def supplier_within_two_hops():
    """The planner's destination query, in part: rows reachable from a
    supplier within two hops, filtered together with other predicates."""
    with dsadb.connect() as db:
        db.execute("CREATE TABLE node (id INTEGER PRIMARY KEY, kind TEXT, cents INTEGER)")
        db.execute("CREATE TABLE link (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER)")
        db.execute("INSERT INTO node VALUES (1,'supplier',0),(2,'depot',0),(3,'product',900),"
                   "(4,'product',150),(5,'product',120),(6,'depot',0)")
        db.execute("INSERT INTO link VALUES (1,1,2),(2,2,3),(3,2,4),(4,6,5),(5,1,4)")
        db.execute("""CREATE PROPERTY GRAPH supply VERTEX TABLES (node KEY (id) LABEL n)
            EDGE TABLES (link KEY (id) SOURCE KEY (a) REFERENCES node (id)
                         DESTINATION KEY (b) REFERENCES node (id) LABEL ships)""")
        got = db.execute("""SELECT p.id FROM node p
            WHERE p.kind = 'product' AND p.cents <= 500 AND EXISTS (
              SELECT 1 FROM GRAPH_TABLE(supply MATCH (s IS n)-[l IS ships]->{1,2}(t IS n)
                                         COLUMNS (s.id AS s, t.id AS t)) g
              WHERE g.s = 1 AND g.t = p.id)
            ORDER BY p.id""")
        check(got, [(4,)], 'within two hops')


def large():
    """Reachability is a search, not an enumeration: from one start in a
    dense cyclic graph whose paths could never be listed."""
    rng = random.Random(7)
    vertices = set(range(1, 3001))
    edges = [(i, rng.randint(1, 3000), rng.randint(1, 3000)) for i in range(1, 12001)]
    by_source = collections.defaultdict(set)
    for e, a, b in edges:
        by_source[a].add(b)
    with dsadb.connect(memory_limit=1 << 28) as db:
        build(db, vertices, edges)
        for start in (1, 77, 2999):
            for m, n in ((1, None), (1, 3), (4, 6), (9, None)):
                q = '{%d,}' % m if n is None else '{%d,%d}' % (m, n)
                got = db.execute("SELECT t FROM GRAPH_TABLE(net MATCH ANY (x IS place WHERE x.id = ?)"
                                 "-[r IS road]->%s(y IS place) COLUMNS (y.id AS t)) g ORDER BY t" % q, (start,))
                cap = m if n is None else n
                seen, frontier = set(), {(start, 0)}
                while frontier:
                    nxt = set()
                    for v, d in frontier:
                        for w in by_source.get(v, ()):
                            st = (w, min(d + 1, cap))
                            if (n is None or d + 1 <= n) and st not in seen:
                                seen.add(st)
                                nxt.add(st)
                    frontier = nxt
                want = sorted({w for w, d in seen if d >= m})
                check([t for (t,) in got], want, ('large', start, m, n))


def filters():
    vertices = set(range(1, 8))
    edges = [(10, 1, 2), (11, 2, 3), (12, 3, 1), (13, 3, 4), (14, 2, 3), (15, 5, 6), (16, 4, 4)]
    with dsadb.connect() as db:
        build(db, vertices, edges)
        for m, n in ((1, None), (2, 3), (1, 1), (3, None)):
            q = '{%d,}' % m if n is None else '{%d,%d}' % (m, n)
            for s in range(1, 8):
                want = [p for p in reachable(vertices, edges, m, n) if p[0] == s]
                check(db.execute(reach_pattern('ANY', m, n).replace('(x IS place)', '(x IS place WHERE x.id = %d)' % s)),
                      want, ('from', s, m, n))
                for t in range(1, 8):
                    sql = reach_pattern('ANY SHORTEST', m, n).replace('(x IS place)', '(x IS place WHERE x.id = ?)')
                    sql = sql.replace('(y IS place)', '(y IS place WHERE y.id = ?)')
                    check(db.execute(sql, (s, t)), [p for p in want if p[1] == t], ('between', s, t, m, n))
        # One path length: filters in a chain too; parameters keep their order around them.
        check(db.execute("SELECT ? AS tag, s, t FROM GRAPH_TABLE(net MATCH (x IS place WHERE x.id = ?)"
                         "-[r IS road]->{2}(y IS place) COLUMNS (x.id AS s, y.id AS t)) g WHERE t > ? ORDER BY t",
                         ('z', 2, 0)), [('z', s, t) for s, t in walks(vertices, edges, 2, 2) if s == 2], 'chain filter')
        failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH (x IS place WHERE x.id = 1)-[r IS road]->{1,2}(y IS place) "
                    "COLUMNS (x.id AS s)) g", '0A000')
        failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH ANY (x IS place WHERE y.id = 1)-[r IS road]->{1,}"
                    "(y IS place) COLUMNS (x.id AS s)) g", '42703')
        failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH ANY (x IS place WHERE x.id = x.id)-[r IS road]->{1,}"
                    "(y IS place) COLUMNS (x.id AS s)) g", '0A000')


def reversed_patterns():
    """(a)<-[e]-(b) is (b)-[e]->(a), for chains, searches and filters."""
    rng = random.Random(11)
    for trial in range(6):
        vertices = set(range(1, 9))
        edges = [(100 + i, rng.randint(1, 8), rng.randint(1, 8)) for i in range(rng.randint(3, 16))]
        with dsadb.connect() as db:
            build(db, vertices, edges)
            for prefix, q in (('', ''), ('', '{2}'), ('', '{1,3}'), ('ANY', '{1,}'), ('ANY SHORTEST', '{2,4}')):
                forward = db.execute("SELECT s, t FROM GRAPH_TABLE(net MATCH %s (x IS place)-[r IS road]->%s"
                                     "(y IS place) COLUMNS (x.id AS s, y.id AS t)) g ORDER BY s, t" % (prefix, q))
                back = db.execute("SELECT s, t FROM GRAPH_TABLE(net MATCH %s (y IS place)<-[r IS road]-%s"
                                  "(x IS place) COLUMNS (x.id AS s, y.id AS t)) g ORDER BY s, t" % (prefix, q))
                check(back, forward, ('reversed', trial, prefix, q))
            for t in range(1, 9):
                who = db.execute("SELECT s FROM GRAPH_TABLE(net MATCH ANY (y IS place WHERE y.id = ?)<-[r IS road]-{1,}"
                                 "(x IS place) COLUMNS (x.id AS s)) g ORDER BY s", (t,))
                check([s for (s,) in who], [s for s, u in reachable(vertices, edges, 1, None) if u == t],
                      ('who reaches', trial, t))
    with dsadb.connect() as db:
        build(db, {7, 8}, [])
        db.execute("CREATE TABLE person (id INTEGER PRIMARY KEY, name TEXT)")
        db.execute("CREATE TABLE lives (id INTEGER PRIMARY KEY, p INTEGER, c INTEGER)")
        db.execute("INSERT INTO person VALUES (1, 'Ann'), (2, 'Bo')")
        db.execute("INSERT INTO lives VALUES (100, 1, 7), (101, 2, 7), (102, 2, 8)")
        db.execute("""CREATE PROPERTY GRAPH home VERTEX TABLES (person KEY (id) LABEL who PROPERTIES (name),
                                                         city KEY (id) LABEL town PROPERTIES (name))
            EDGE TABLES (lives KEY (id) SOURCE KEY (p) REFERENCES person (id)
                         DESTINATION KEY (c) REFERENCES city (id) LABEL lives_in)""")
        got = db.execute("SELECT * FROM GRAPH_TABLE(home MATCH (c IS town WHERE c.id = ?)<-[l IS lives_in]-(w IS who) "
                         "COLUMNS (c.name AS town, w.name AS resident, l.id AS edge)) g ORDER BY 2", (7,))
        check(got, [('c7', 'Ann', 100), ('c7', 'Bo', 101)], 'reversed between two tables')
        failure(db, "SELECT * FROM GRAPH_TABLE(home MATCH (w IS who)<-[l IS lives_in]-(c IS town) "
                    "COLUMNS (w.id AS w)) g", '42704')


def undirected():
    """-[e]- reads each edge both ways; a loop is one edge, once."""
    rng = random.Random(13)
    for trial in range(8):
        vertices = set(range(1, 8))
        edges = [(100 + i, rng.randint(1, 8), rng.randint(1, 7)) for i in range(rng.randint(2, 12))]
        both = edges + [(e, b, a) for e, a, b in edges if a != b]
        with dsadb.connect() as db:
            build(db, vertices, edges)
            for m, n in ((1, 1), (1, 2), (2, 3)):
                got = db.execute(pattern(m, n).replace('-[r IS road]->', '-[r IS road]-'))
                check(got, walks(vertices, both, m, n), ('undirected walks', trial, m, n))
            for m, n in ((1, None), (2, 4)):
                got = db.execute(reach_pattern('ANY', m, n).replace('-[r IS road]->', '-[r IS road]-'))
                check(got, reachable(vertices, both, m, n), ('undirected reach', trial, m, n))
            got = db.execute("SELECT s, e, t FROM GRAPH_TABLE(net MATCH (x IS place WHERE x.id = ?)-[r IS road]-"
                             "(y IS place) COLUMNS (x.id AS s, r.id AS e, y.id AS t)) g ORDER BY e, t", (3,))
            check(got, sorted(((3, e, b) for e, a, b in both if a == 3 and b in vertices), key=lambda r: (r[1], r[2])),
                  ('undirected edge keys', trial))
    with dsadb.connect() as db:
        build(db, {7, 8}, [])
        db.execute("CREATE TABLE person (id INTEGER PRIMARY KEY, name TEXT)")
        db.execute("CREATE TABLE lives (id INTEGER PRIMARY KEY, p INTEGER, c INTEGER)")
        db.execute("INSERT INTO person VALUES (1, 'Ann'), (2, 'Bo')")
        db.execute("INSERT INTO lives VALUES (100, 1, 7), (101, 2, 7), (102, 2, 8)")
        db.execute("""CREATE PROPERTY GRAPH home VERTEX TABLES (person KEY (id) LABEL who PROPERTIES (name),
                                                         city KEY (id) LABEL town PROPERTIES (name))
            EDGE TABLES (lives KEY (id) SOURCE KEY (p) REFERENCES person (id)
                         DESTINATION KEY (c) REFERENCES city (id) LABEL lives_in)""")
        for sql in ("(c IS town WHERE c.name = 'c7')-[l IS lives_in]-(w IS who)",
                    "(w IS who)-[l IS lives_in]-(c IS town WHERE c.name = 'c7')"):
            check(db.execute("SELECT * FROM GRAPH_TABLE(home MATCH %s COLUMNS (c.name AS town, w.name AS resident)) g "
                             "ORDER BY 2" % sql), [('c7', 'Ann'), ('c7', 'Bo')], ('either end', sql))


def property_filters():
    vertices = set(range(1, 7))
    edges = [(10, 1, 2), (11, 2, 3), (12, 3, 4), (13, 4, 5), (14, 5, 6), (15, 3, 1)]
    with dsadb.connect() as db:
        build(db, vertices, edges)
        for s in range(1, 7):
            want = [p for p in reachable(vertices, edges, 1, None) if p[0] == s]
            got = db.execute(reach_pattern('ANY', 1, None).replace('(x IS place)', '(x IS place WHERE x.name = ?)'),
                             ('c%d' % s,))
            check(got, want, ('by name', s))
        got = db.execute("SELECT s FROM GRAPH_TABLE(net MATCH ANY (x IS place)-[r IS road]->{1,}"
                         "(y IS place WHERE y.name = ?) COLUMNS (x.id AS s)) g ORDER BY s", ('c6',))
        check([s for (s,) in got], sorted(s for s, t in reachable(vertices, edges, 1, None) if t == 6), 'to a name')
        db.execute("ALTER TABLE city ADD COLUMN secret TEXT")
        failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH ANY (x IS place WHERE x.secret = 'a')-[r IS road]->{1,}"
                    "(y IS place) COLUMNS (x.id AS s)) g", '42703')
        db.execute("CREATE ROLE viewer")
        for sql in ("GRANT SELECT ON city TO viewer", "GRANT SELECT ON road TO viewer",
                    "ALTER TABLE city ENABLE ROW LEVEL SECURITY", "CREATE POLICY seen ON city USING (id <> 3)"):
            db.execute(sql)
        db.execute("SET SESSION AUTHORIZATION viewer")
        got = db.execute(reach_pattern('ANY', 1, None).replace('(x IS place)', "(x IS place WHERE x.name = 'c1')"))
        check(got, [p for p in reachable(vertices - {3}, edges, 1, None) if p[0] == 1], 'by name under a policy')
        db.execute("SET SESSION AUTHORIZATION DEFAULT")


def errors():
    with dsadb.connect() as db:
        build(db, {1, 2}, [(10, 1, 2)])
        for bad in ('ANY {0,}', 'ANY {2,1}', 'ANY {1,70000}'):
            failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH %s(x IS place)-[r IS road]->%s(y IS place) "
                        "COLUMNS (x.id AS s)) g" % tuple(bad.split(' ')[0:1] + bad.split(' ')[1:]), '22023')
        failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH (x IS place)-[r IS road]->{1,}(y IS place) "
                    "COLUMNS (x.id AS s)) g", '42601')
        failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH ANY (x IS place)-[r IS road]->(y IS place) "
                    "COLUMNS (r.id AS e)) g", '0A000')
        for bad in ('{0,2}', '{3,2}', '{1,9}', '{0}'):
            failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH (x IS place)-[r IS road]->%s(y IS place) "
                        "COLUMNS (x.id AS s)) g" % bad, '22023')
        failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH (x IS place)-[r IS road]->{1,2}(y IS place) "
                    "COLUMNS (r.id AS e)) g", '0A000')
        db.execute("CREATE TABLE person (id INTEGER PRIMARY KEY)")
        db.execute("CREATE TABLE lives (id INTEGER PRIMARY KEY, p INTEGER, c INTEGER)")
        db.execute("""CREATE PROPERTY GRAPH home VERTEX TABLES (person KEY (id) LABEL who, city KEY (id) LABEL town)
            EDGE TABLES (lives KEY (id) SOURCE KEY (p) REFERENCES person (id)
                         DESTINATION KEY (c) REFERENCES city (id) LABEL lives_in)""")
        failure(db, "SELECT * FROM GRAPH_TABLE(home MATCH (x IS who)-[r IS lives_in]->{1,2}(y IS town) "
                    "COLUMNS (x.id AS s)) g", '0A000')
        check(db.execute("SELECT * FROM GRAPH_TABLE(home MATCH (x IS who)-[r IS lives_in]->{1}(y IS town) "
                         "COLUMNS (x.id AS s)) g"), [], 'one hop between two tables')


randomized(2026)
eight_hops()
policies()
supplier_within_two_hops()
large()
filters()
reversed_patterns()
undirected()
property_filters()
errors()
print("quantified GRAPH_TABLE: %d checks passed" % checks)
