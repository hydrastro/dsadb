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
        # Several lengths with a filter: filtered around all of them.
        for s in range(1, 8):
            got = db.execute("SELECT s, t FROM GRAPH_TABLE(net MATCH (x IS place WHERE x.id = ?)-[r IS road]->{1,3}"
                             "(y IS place) COLUMNS (x.id AS s, y.id AS t)) g WHERE t >= ? ORDER BY s, t", (s, 0))
            check(got, [p for p in walks(vertices, edges, 1, 3) if p[0] == s], ('several lengths, filtered', s))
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


def segment_walks(vertices, edges, direction, m, n):
    """Counter of (s, t) walks of m..n edges of one edge pattern."""
    oriented = []
    for e, a, b in edges:
        if direction in ('->', '-'):
            oriented.append((e, a, b))
        if direction == '<-' or (direction == '-' and a != b):
            oriented.append((e, b, a))
    return collections.Counter(walks(vertices, oriented, m, n))


def multi_segment():
    """Patterns of several edge patterns against walks composed segment by
    segment: (x)-[road]->{..}(y)-[rail]-(z) and the like, with filters."""
    rng = random.Random(17)
    shapes = [(('->', 1, 1), ('->', 1, 1)), (('->', 1, 2), ('-', 1, 1)), (('<-', 1, 1), ('->', 2, 2)),
              (('-', 1, 2), ('<-', 1, 2)), (('->', 1, 1), ('->', 1, 1), ('-', 1, 1))]
    for trial in range(6):
        vertices = set(range(1, 7))
        roads = [(100 + i, rng.randint(1, 7), rng.randint(1, 6)) for i in range(rng.randint(2, 10))]
        rails = [(200 + i, rng.randint(1, 6), rng.randint(1, 7)) for i in range(rng.randint(2, 8))]
        with dsadb.connect() as db:
            build(db, vertices, roads)
            db.execute("CREATE TABLE rail (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER)")
            for row in rails:
                db.execute("INSERT INTO rail VALUES (?, ?, ?)", row)
            db.execute("DROP PROPERTY GRAPH net")
            db.execute("""CREATE PROPERTY GRAPH net VERTEX TABLES (city KEY (id) LABEL place PROPERTIES (name))
                EDGE TABLES (road KEY (id) SOURCE KEY (a) REFERENCES city (id) DESTINATION KEY (b) REFERENCES city (id) LABEL road,
                             rail KEY (id) SOURCE KEY (a) REFERENCES city (id) DESTINATION KEY (b) REFERENCES city (id) LABEL rail)""")
            for shape in shapes:
                text = '(v0 IS place)'
                pairs = collections.Counter({(v, v): 1 for v in vertices})
                for i, (direction, m, n) in enumerate(shape):
                    label, edges = ('road', roads) if i % 2 == 0 else ('rail', rails)
                    q = '' if (m, n) == (1, 1) else ('{%d}' % m if m == n else '{%d,%d}' % (m, n))
                    arrow = {'->': '-[e%d IS %s]->', '<-': '<-[e%d IS %s]-', '-': '-[e%d IS %s]-'}[direction] % (i, label)
                    text += '%s%s(v%d IS place)' % (arrow, q, i + 1)
                    step = segment_walks(vertices, edges, direction, m, n)
                    composed = collections.Counter()
                    for (a, b), c in pairs.items():
                        for (b2, t), c2 in step.items():
                            if b == b2:
                                composed[(a, t)] += c * c2
                    pairs = composed
                last = len(shape)
                want = sorted(p for p, c in pairs.items() for _ in range(c))
                got = db.execute("SELECT s, t FROM GRAPH_TABLE(net MATCH %s COLUMNS (v0.id AS s, v%d.id AS t)) g "
                                 "ORDER BY s, t" % (text, last))
                check(got, want, ('multi', trial, shape))
                for start in (1, 4):
                    got = db.execute("SELECT s, t FROM GRAPH_TABLE(net MATCH %s COLUMNS (v0.id AS s, v%d.id AS t)) g "
                                     "WHERE t > ? ORDER BY s, t" % (text.replace('(v0 IS place)', '(v0 IS place WHERE v0.name = ?)', 1), last),
                                     ('c%d' % start, 0))
                    check(got, [p for p in want if p[0] == start], ('multi filtered', trial, shape, start))
    with dsadb.connect() as db:
        for sql in ("CREATE TABLE supplier (id INTEGER PRIMARY KEY, name TEXT)",
                    "CREATE TABLE depot (id INTEGER PRIMARY KEY, city TEXT)",
                    "CREATE TABLE product (id INTEGER PRIMARY KEY, title TEXT)",
                    "CREATE TABLE ships (id INTEGER PRIMARY KEY, s INTEGER, d INTEGER)",
                    "CREATE TABLE stocks (id INTEGER PRIMARY KEY, d INTEGER, p INTEGER, qty INTEGER)",
                    "INSERT INTO supplier VALUES (1, 'Acme'), (2, 'Bolt')",
                    "INSERT INTO depot VALUES (10, 'Rome'), (11, 'Oslo'), (12, 'Kyiv')",
                    "INSERT INTO product VALUES (100, 'bike'), (101, 'car'), (102, 'tram')",
                    "INSERT INTO ships VALUES (1, 1, 10), (2, 1, 11), (3, 2, 12)",
                    "INSERT INTO stocks VALUES (1, 10, 100, 5), (2, 11, 101, 7), (3, 12, 102, 1), (4, 12, 100, 2)",
                    """CREATE PROPERTY GRAPH supply VERTEX TABLES (supplier KEY (id) LABEL firm PROPERTIES (name),
                         depot KEY (id) LABEL depot PROPERTIES (city), product KEY (id) LABEL item PROPERTIES (title))
                       EDGE TABLES (ships KEY (id) SOURCE KEY (s) REFERENCES supplier (id) DESTINATION KEY (d) REFERENCES depot (id) LABEL ships,
                         stocks KEY (id) SOURCE KEY (d) REFERENCES depot (id) DESTINATION KEY (p) REFERENCES product (id)
                         LABEL stocks PROPERTIES (qty))"""):
            db.execute(sql)
        q = ("SELECT * FROM GRAPH_TABLE(supply MATCH (f IS firm)-[s IS ships]->(d IS depot)-[k IS stocks]->(i IS item) "
             "COLUMNS (f.name AS firm, d.city AS depot, i.title AS item, k.qty AS qty)) g ORDER BY 1, 2, 3")
        everything = [('Acme', 'Oslo', 'car', 7), ('Acme', 'Rome', 'bike', 5), ('Bolt', 'Kyiv', 'bike', 2), ('Bolt', 'Kyiv', 'tram', 1)]
        check(db.execute(q), everything, 'supplier to product')
        check(db.execute(q.replace('(i IS item)', '(i IS item WHERE i.title = ?)'), ('bike',)),
              [r for r in everything if r[2] == 'bike'], 'supplier to a product')
        back = ("SELECT * FROM GRAPH_TABLE(supply MATCH (i IS item WHERE i.id = 100)<-[k IS stocks]-(d IS depot)<-[s IS ships]-"
                "(f IS firm) COLUMNS (f.name AS firm, d.city AS depot)) g ORDER BY 1")
        check(db.execute(back), [('Acme', 'Rome'), ('Bolt', 'Kyiv')], 'product to supplier')
        db.execute("CREATE ROLE buyer")
        for sql in ("GRANT SELECT ON supplier TO buyer", "GRANT SELECT ON depot TO buyer", "GRANT SELECT ON product TO buyer",
                    "GRANT SELECT ON ships TO buyer", "GRANT SELECT ON stocks TO buyer",
                    "ALTER TABLE depot ENABLE ROW LEVEL SECURITY", "CREATE POLICY open_depots ON depot USING (city <> 'Kyiv')"):
            db.execute(sql)
        db.execute("SET SESSION AUTHORIZATION buyer")
        check(db.execute(q), [r for r in everything if r[1] != 'Kyiv'], 'hidden middle depot')
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        db.execute("REVOKE SELECT ON stocks FROM buyer")
        db.execute("SET SESSION AUTHORIZATION buyer")
        failure(db, q, '42501')
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        for bad, state in (("(f IS firm)-[s IS ships]->(d IS depot)-[s IS stocks]->(i IS item)", '42712'),
                           ("(f IS firm)-[s IS ships]->(i IS item)-[k IS stocks]->(d IS depot)", '42704'),
                           ("(f IS firm)-[s IS ships]->(d IS depot)-[k IS stocks]->{1,2}(i IS item)", '0A000'),
                           ("ANY (f IS firm)-[s IS ships]->(d IS depot)-[k IS stocks]->{1,}(i IS item)", '0A000')):
            failure(db, "SELECT * FROM GRAPH_TABLE(supply MATCH %s COLUMNS (f.id AS a)) g" % bad, state)
        # ANY: one row per pair of ends, through hidden depots too.
        anyq = ("SELECT * FROM GRAPH_TABLE(supply MATCH ANY (f IS firm)-[s IS ships]->(d IS depot)-[k IS stocks]->"
                "(i IS item) COLUMNS (f.name AS firm, i.title AS item)) g ORDER BY 1, 2")
        check(db.execute(anyq), [('Acme', 'bike'), ('Acme', 'car'), ('Bolt', 'bike'), ('Bolt', 'tram')], 'any firm to item')
        check(db.execute(anyq.replace('(d IS depot)', "(d IS depot WHERE d.city = 'Kyiv')")),
              [('Bolt', 'bike'), ('Bolt', 'tram')], 'any through one depot')
        db.execute("GRANT SELECT ON stocks TO buyer")
        db.execute("SET SESSION AUTHORIZATION buyer")
        check(db.execute(anyq), [('Acme', 'bike'), ('Acme', 'car')], 'any skips a hidden depot')
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        # Reading the path's other elements keeps one path for each pair of
        # ends: any of the walks between them.
        for cols in ("d.city AS a", "s.id AS a", "k.qty AS a"):
            walks = "(f IS firm)-[s IS ships]->(d IS depot)-[k IS stocks]->(i IS item)"
            columns = "COLUMNS (f.name AS firm, i.title AS item, %s)) g" % cols
            every = db.execute("SELECT * FROM GRAPH_TABLE(supply MATCH %s %s" % (walks, columns))
            one = db.execute("SELECT * FROM GRAPH_TABLE(supply MATCH ANY %s %s" % (walks, columns))
            check(sorted(r[:2] for r in one), sorted(set(r[:2] for r in every)), ('a path for each pair', cols))
            check(all(r in every for r in one), True, ('a walk of the pair', cols))


def reach_segments(vertices, shape, edge_sets, filters):
    """(s, t) once when a walk matches the pattern: a search over states
    (vertex, edge pattern, length), lengths capped as the engine caps them."""
    steps = []
    for (direction, m, n), edges in zip(shape, edge_sets):
        out = collections.defaultdict(set)
        for e, a, b in edges:
            if a in vertices and b in vertices:
                if direction in ('->', '-'):
                    out[a].add(b)
                if direction in ('<-', '-'):
                    out[b].add(a)
        steps.append(out)
    last = len(shape) - 1
    found = set()
    for s in vertices:
        if filters[0] is not None and s != filters[0]:
            continue
        seen = set((w, 0, 1) for w in steps[0][s])
        todo = list(seen)
        while todo:
            v, g, d = todo.pop()
            direction, m, n = shape[g]
            cap = m if n is None else n
            nxt = []
            if n is None or d < n:
                nxt += [(w, g, min(d + 1, cap)) for w in steps[g][v]]
            if g < last and d >= m and (filters[g + 1] is None or v == filters[g + 1]):
                nxt += [(w, g + 1, 1) for w in steps[g + 1][v]]
            for state in nxt:
                if state not in seen:
                    seen.add(state)
                    todo.append(state)
        for v, g, d in seen:
            if g == last and d >= shape[last][1] and (filters[-1] is None or v == filters[-1]):
                found.add((s, v))
    return sorted(found)


def native_search():
    """MATCH ANY over integer keys runs natively (native_graph_search on)
    or as the recursive query (off): the same rows, against the model,
    for each direction, filters at either end, minimum lengths above one,
    bounded and open lengths, edges to missing or hidden vertices, a row
    policy, parameters and repeated executions."""
    rng = random.Random(71)
    for trial in range(10):
        key = 'INTEGER'   # Property graph keys are INTEGER.
        vertices = set(range(1, rng.randint(4, 12)))
        edges = [(100 + i, rng.randint(1, max(vertices) + 2), rng.randint(1, max(vertices) + 2))
                 for i in range(rng.randint(2, 25))]
        lit = (lambda v: "'k%d'" % v) if key == 'TEXT' else str
        back = (lambda v: int(v[1:])) if key == 'TEXT' else (lambda v: v)
        with dsadb.connect() as db:
            db.execute("CREATE TABLE spot (id %s PRIMARY KEY, kind INTEGER)" % key)
            db.execute("CREATE TABLE hop (id INTEGER PRIMARY KEY, a %s, b %s)" % (key, key))
            for v in vertices:
                db.execute("INSERT INTO spot VALUES (%s, %d)" % (lit(v), v % 3))
            for e, a, b in edges:
                db.execute("INSERT INTO hop VALUES (%d, %s, %s)" % (e, lit(a), lit(b)))
            db.execute("CREATE PROPERTY GRAPH mesh VERTEX TABLES (spot KEY (id) LABEL spot PROPERTIES (kind)) "
                       "EDGE TABLES (hop KEY (id) SOURCE KEY (a) REFERENCES spot (id) "
                       "DESTINATION KEY (b) REFERENCES spot (id) LABEL hop)")
            for lo, hi in ((1, 1), (1, 3), (2, 4), (1, None), (2, None), (3, None)):
                q = '{%d,%s}' % (lo, '' if hi is None else hi)
                want = reachable(vertices, edges, lo, hi)
                for arrow in ('->', '<-', '-'):
                    if arrow == '->':
                        pattern = "(x IS spot)-[e IS hop]->%s(y IS spot)" % q
                        model = want
                    elif arrow == '<-':
                        pattern = "(x IS spot)<-[e IS hop]-%s(y IS spot)" % q
                        model = {(t, s) for s, t in reachable(vertices, [(e, b, a) for e, a, b in edges], lo, hi)}
                        model = {(s, t) for t, s in model}
                    else:
                        pattern = "(x IS spot)-[e IS hop]-%s(y IS spot)" % q
                        both = edges + [(e + 1000, b, a) for e, a, b in edges]
                        model = reachable(vertices, both, lo, hi)
                    rows = {}
                    for setting in ('on', 'off'):
                        db.execute("SET native_graph_search = %s" % setting)
                        sql = ("SELECT s, t FROM GRAPH_TABLE (mesh MATCH ANY %s COLUMNS (x.id AS s, y.id AS t)) g"
                               "%s" % (pattern, ' ' * (setting == 'off')))
                        rows[setting] = sorted((back(s), back(t)) for s, t in db.execute(sql))
                        plan = db.execute("EXPLAIN " + sql)[0][0]
                        check(['NATIVE BREADTH FIRST' in plan], [setting == 'on' and key != 'TEXT'],
                              ('plan', trial, key, setting, arrow, q))
                    check(rows['on'], rows['off'], ('native', trial, key, arrow, q))
                    check(rows['on'], sorted(model), ('native model', trial, key, arrow, q))
                db.execute("SET native_graph_search = on")
                # A filter at the start, at the end, and a parameter.
                for v in sorted(vertices)[:3]:
                    q2 = ("SELECT t FROM GRAPH_TABLE (mesh MATCH ANY (x IS spot WHERE x.id = ?)-[e IS hop]->%s"
                          "(y IS spot) COLUMNS (y.id AS t)) g" % q)
                    check(sorted(back(t) for (t,) in db.execute(q2, (lit(v).strip("'"),) if key == 'TEXT' else (v,))),
                          sorted(t for s, t in want if s == v), ('start filter', trial, key, q, v))
                    q3 = ("SELECT s FROM GRAPH_TABLE (mesh MATCH ANY (x IS spot)-[e IS hop]->%s"
                          "(y IS spot WHERE y.id = %s) COLUMNS (x.id AS s)) g" % (q, lit(v)))
                    check(sorted(back(s) for (s,) in db.execute(q3)), sorted(s for s, t in want if t == v),
                          ('end filter', trial, key, q, v))
            # A row policy hides vertices from a role: their edges go too.
            for sql in ("CREATE ROLE walker", "GRANT SELECT ON spot TO walker", "GRANT SELECT ON hop TO walker",
                        "ALTER TABLE spot ENABLE ROW LEVEL SECURITY", "CREATE POLICY some ON spot USING (kind <> 1)",
                        "SET SESSION AUTHORIZATION walker"):
                db.execute(sql)
            seen = {v for v in vertices if v % 3 != 1}
            for setting in ('on', 'off'):
                db.execute("SET native_graph_search = %s" % setting)
                got = db.execute("SELECT s, t FROM GRAPH_TABLE (mesh MATCH ANY (x IS spot)-[e IS hop]->{1,}"
                                 "(y IS spot) COLUMNS (x.id AS s, y.id AS t)) g" + ' ' * (setting == 'off'))
                check(sorted((back(s), back(t)) for s, t in got), sorted(reachable(seen, edges, 1, None)),
                      ('policy', trial, key, setting))


def multi_segment_any():
    """MATCH ANY over several edge patterns: one row per pair of ends,
    against a search of its own, and against DISTINCT over the walks
    when every length is bounded."""
    rng = random.Random(29)
    shapes = [(('->', 1, 1), ('->', 1, 1)), (('->', 1, 3), ('-', 1, 1)), (('<-', 2, None), ('->', 1, 2)),
              (('-', 1, None), ('<-', 1, 1)), (('->', 1, 1), ('->', 2, 4), ('-', 1, None)),
              (('->', 3, 3), ('->', 1, None))]
    for trial in range(8):
        vertices = set(range(1, 9))
        roads = [(100 + i, rng.randint(1, 9), rng.randint(1, 8)) for i in range(rng.randint(3, 14))]
        rails = [(200 + i, rng.randint(1, 8), rng.randint(1, 9)) for i in range(rng.randint(3, 10))]
        with dsadb.connect() as db:
            build(db, vertices, roads)
            db.execute("CREATE TABLE rail (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER)")
            for row in rails:
                db.execute("INSERT INTO rail VALUES (?, ?, ?)", row)
            db.execute("DROP PROPERTY GRAPH net")
            db.execute("""CREATE PROPERTY GRAPH net VERTEX TABLES (city KEY (id) LABEL place PROPERTIES (name))
                EDGE TABLES (road KEY (id) SOURCE KEY (a) REFERENCES city (id) DESTINATION KEY (b) REFERENCES city (id) LABEL road,
                             rail KEY (id) SOURCE KEY (a) REFERENCES city (id) DESTINATION KEY (b) REFERENCES city (id) LABEL rail)""")
            for shape in shapes:
                for filtered in (None, 0, 1, -1):
                    fixed = [None] * (len(shape) + 1)
                    if filtered is not None:
                        fixed[filtered] = rng.randint(1, 8)
                    text = '(v0 IS place%s)' % (' WHERE v0.id = %d' % fixed[0] if fixed[0] else '')
                    edge_sets = []
                    for i, (direction, m, n) in enumerate(shape):
                        label, edges = ('road', roads) if i % 2 == 0 else ('rail', rails)
                        edge_sets.append(edges)
                        if n is None:
                            q = '{%d,}' % m
                        else:
                            q = '' if (m, n) == (1, 1) else ('{%d}' % m if m == n else '{%d,%d}' % (m, n))
                        arrow = {'->': '-[e%d IS %s]->', '<-': '<-[e%d IS %s]-', '-': '-[e%d IS %s]-'}[direction] % (i, label)
                        here = fixed[i + 1]
                        text += '%s%s(v%d IS place%s)' % (arrow, q, i + 1,
                                                          ' WHERE v%d.name = %s' % (i + 1, "'c%d'" % here) if here else '')
                    last = len(shape)
                    want = reach_segments(vertices, shape, edge_sets, fixed)
                    for prefix in ('ANY', 'ANY SHORTEST'):
                        got = db.execute("SELECT s, t FROM GRAPH_TABLE(net MATCH %s %s COLUMNS (v0.id AS s, v%d.id AS t)) g "
                                         "ORDER BY s, t" % (prefix, text, last))
                        check(got, want, ('any multi', trial, shape, fixed, prefix))
                    arms = 1
                    for direction, m, n in shape:
                        arms *= 0 if n is None else n - m + 1
                    if 0 < arms <= 64:
                        got = db.execute("SELECT DISTINCT s, t FROM GRAPH_TABLE(net MATCH %s COLUMNS (v0.id AS s, v%d.id AS t)) g "
                                         "ORDER BY s, t" % (text, last))
                        check(got, want, ('walks agree', trial, shape, fixed))


def errors():
    with dsadb.connect() as db:
        build(db, {1, 2}, [(10, 1, 2)])
        for bad in ('ANY {0,}', 'ANY {2,1}', 'ANY {1,70000}'):
            failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH %s(x IS place)-[r IS road]->%s(y IS place) "
                        "COLUMNS (x.id AS s)) g" % tuple(bad.split(' ')[0:1] + bad.split(' ')[1:]), '22023')
        failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH (x IS place)-[r IS road]->{1,}(y IS place) "
                    "COLUMNS (x.id AS s)) g", '42601')
        failure(db, "SELECT * FROM GRAPH_TABLE(net MATCH ANY (x IS place)-[r IS road]->{1,}(y IS place) "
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
multi_segment()
multi_segment_any()
native_search()
errors()
print("quantified GRAPH_TABLE: %d checks passed" % checks)
