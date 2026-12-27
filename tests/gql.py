"""GQL queries against a Python oracle on random graphs of two vertex
labels and two edge labels: labels written as : or IS, inferred, as
expressions (| & ! %) and missing, over a union of the labels that fit,
property maps, vertex WHERE, edges in each direction, quantified and ANY
paths, path modes (TRAIL, ACYCLIC, SIMPLE) and searches (ANY k, ANY and
ALL SHORTEST, SHORTEST k, GROUPS) against the model's walks, several
path patterns joined on shared variables, several MATCH
statements, OPTIONAL MATCH with and without WHERE, FILTER, LET, RETURN
with DISTINCT, *, aliases, aggregates and GROUP BY, ORDER BY,
SKIP/OFFSET and LIMIT, bare element variables, ? parameters, composite
queries (UNION, EXCEPT, INTERSECT, ALL, OTHERWISE), EXPLAIN, column
names, a row policy, and the errors for what is not supported."""
import collections
import importlib.util
import random
import sys

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
checks = 0


def check(got, want, label):
    global checks
    if got != want:
        raise AssertionError((label, got, want))
    checks += 1


def failure(db, sql, part, label, args=()):
    global checks
    try:
        db.execute(sql, args)
    except dsadb.Error as error:
        if part not in str(error):
            raise AssertionError((label, str(error)))
        checks += 1
        return
    raise AssertionError((label, 'accepted'))


GRAPH = """CREATE PROPERTY GRAPH world
  VERTEX TABLES (person KEY (id) LABEL person PROPERTIES (name, age),
                 city KEY (id) LABEL city PROPERTIES (name))
  EDGE TABLES (knows KEY (id) SOURCE KEY (a) REFERENCES person (id)
                     DESTINATION KEY (b) REFERENCES person (id) LABEL knows PROPERTIES (since),
               lives KEY (id) SOURCE KEY (who) REFERENCES person (id)
                     DESTINATION KEY (place) REFERENCES city (id) LABEL lives)"""


def build(db, rng):
    db.execute("CREATE TABLE person (id INTEGER PRIMARY KEY, name TEXT, age INTEGER)")
    db.execute("CREATE TABLE city (id INTEGER PRIMARY KEY, name TEXT)")
    db.execute("CREATE TABLE knows (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, since INTEGER)")
    db.execute("CREATE TABLE lives (id INTEGER PRIMARY KEY, who INTEGER, place INTEGER)")
    people = {i: ('p%d' % i, rng.randint(18, 70)) for i in range(1, rng.randint(6, 14))}
    cities = {100 + i: 'c%d' % i for i in range(rng.randint(2, 4))}
    knows = {}
    for k in range(rng.randint(5, 30)):
        knows[1000 + k] = (rng.choice(list(people)), rng.choice(list(people)), rng.randint(1990, 2020))
    lives = {}
    for k, p in enumerate(people):
        if rng.random() < 0.8:
            lives[5000 + k] = (p, rng.choice(list(cities)))
    for i, (n, a) in people.items():
        db.execute("INSERT INTO person VALUES (?, ?, ?)", (i, n, a))
    for i, n in cities.items():
        db.execute("INSERT INTO city VALUES (?, ?)", (i, n))
    for i, (a, b, s) in knows.items():
        db.execute("INSERT INTO knows VALUES (?, ?, ?, ?)", (i, a, b, s))
    for i, (w, p) in lives.items():
        db.execute("INSERT INTO lives VALUES (?, ?, ?)", (i, w, p))
    db.execute(GRAPH)
    return people, cities, knows, lives


def walks(knows, start, lo, hi):
    """Ends of walks of lo..hi knows edges from start, with multiplicity."""
    out = collections.defaultdict(list)
    for a, b, s in knows.values():
        out[a].append(b)
    ends = []
    frontier = [start]
    for step in range(1, hi + 1):
        frontier = [b for a in frontier for b in out[a]]
        if step >= lo:
            ends.extend(frontier)
    return ends


def reach(knows, start, lo):
    out = collections.defaultdict(set)
    for a, b, s in knows.values():
        out[a].add(b)
    seen = set()
    frontier = {(start, 0)}
    found = set()
    while frontier:
        nxt = set()
        for v, d in frontier:
            for w in out[v]:
                state = (w, min(d + 1, lo))
                if state not in seen:
                    seen.add(state)
                    nxt.add(state)
                    if state[1] >= lo:
                        found.add(w)
        frontier = nxt
    return found


def oracle(db, rng, people, cities, knows, lives):
    name = {i: n for i, (n, a) in people.items()}
    age = {i: a for i, (n, a) in people.items()}
    sorted_rows = lambda rows: sorted(rows, key=repr)
    q = db.execute("MATCH (a:person)-[e:knows]->(b:person) WHERE a.age < b.age RETURN a.name, b.name, e.since")
    check(sorted_rows(q), sorted_rows([(name[a], name[b], s) for a, b, s in knows.values() if age[a] < age[b]]), 'edge')
    q = db.execute("MATCH (a IS person)<-[e IS knows]-(b IS person) RETURN a.name, b.name")
    check(sorted_rows(q), sorted_rows([(name[b], name[a]) for a, b, s in knows.values()]), 'reverse')
    q = db.execute("MATCH (a)-[:knows]-(b) RETURN a, b")
    both = []
    for a, b, s in knows.values():
        both.append((a, b))
        if a != b:
            both.append((b, a))
    check(sorted_rows(q), sorted_rows(both), 'either direction')
    q = db.execute("MATCH (p)-[:lives]->(c) RETURN c.name, count(*) AS n GROUP BY c.name")
    count = collections.Counter(cities[c] for w, c in lives.values())
    check(sorted_rows(q), sorted_rows(count.items()), 'group by city')
    q = db.execute("MATCH (a)-[:knows]->(b), (b)-[:lives]->(c) RETURN a.name, c.name")
    where = {w: c for w, c in lives.values()}
    check(sorted_rows(q), sorted_rows([(name[a], cities[where[b]]) for a, b, s in knows.values() if b in where]),
          'two paths')
    q = db.execute("MATCH (a)-[:knows]->(b)-[:lives]->(c:city) RETURN DISTINCT c.name ORDER BY c.name")
    check(q, [(n,) for n in sorted({cities[where[b]] for a, b, s in knows.values() if b in where})], 'chain')
    for start in rng.sample(list(people), min(3, len(people))):
        for lo, hi in ((1, 1), (1, 2), (2, 3), (1, 3)):
            q = db.execute("MATCH (a {name: ?})-[:knows]->{%d,%d}(b) RETURN b.name" % (lo, hi), (name[start],))
            check(sorted_rows(q), sorted_rows([(name[b],) for b in walks(knows, start, lo, hi)]), ('walks', lo, hi))
        for lo in (1, 2):
            q = db.execute("MATCH ANY (a WHERE a.name = ?)-[:knows]->{%d,}(b) RETURN b.name" % lo, (name[start],))
            check(sorted_rows(q), sorted_rows([(name[b],) for b in reach(knows, start, lo)]), ('any', lo))
            q = db.execute("MATCH ANY SHORTEST (a {name: ?})-[:knows]->{%d,}(b)-[:lives]->(c) RETURN c.name"
                           % lo, (name[start],))
            check(sorted_rows(q), sorted_rows([(n,) for n in {cities[where[b]] for b in reach(knows, start, lo)
                                                              if b in where}]), ('any then lives', lo))
    q = db.execute("MATCH (a:person) RETURN a.name ORDER BY a.age DESC, a.name SKIP 1 LIMIT 3")
    check(q, [(n,) for n, a in sorted(people.values(), key=lambda r: (-r[1], r[0]))[1:4]], 'order skip limit')
    q = db.execute("MATCH (a:person) WHERE a.age > ? RETURN a.name ORDER BY a.name OFFSET ? LIMIT ?", (30, 1, 2))
    check(q, [(n,) for n, a in sorted(people.values()) if a > 30][1:3], 'parameters')
    labels(db, people, cities, knows, lives)
    chained(db, people, cities, knows, lives)
    path_values(db, people, cities, knows, lives)
    path_searches(db, rng, people, knows)


def path_values(db, people, cities, knows, lives):
    """p = ...: the path's keys as a JSON array; PATH_LENGTH, NODES and
    EDGES of it."""
    sorted_rows = lambda rows: sorted(rows, key=repr)
    j = lambda *keys: '[' + ','.join(str(k) for k in keys) + ']'
    q = db.execute("MATCH p = (a:person)-[e:knows]->(b) RETURN p, path_length(p), nodes(p), edges(p)")
    check(sorted_rows(q), sorted_rows([(j(a, k, b), 1, j(a, b), j(k)) for k, (a, b, s) in knows.items()]), 'path value')
    where = {w: (k, c) for k, (w, c) in lives.items()}
    q = db.execute("MATCH p = (a)-[:knows]->(b)-[:lives]->(c) RETURN p, length(p)")
    check(sorted_rows(q), sorted_rows([(j(a, k, b, where[b][0], where[b][1]), 2) for k, (a, b, s) in knows.items()
                                       if b in where]), 'a longer path')
    q = db.execute("MATCH p = (a)-[e]->(b) RETURN p")
    edges = [j(a, k, b) for k, (a, b, s) in knows.items()] + [j(w, k, c) for k, (w, c) in lives.items()]
    check(sorted_rows(q), sorted_rows([(x,) for x in edges]), 'a path over label alternatives')
    q = db.execute("MATCH p = (a:person) RETURN p NEXT RETURN p")
    check(sorted_rows(q), sorted_rows([(j(i),) for i in people]), 'a path value across NEXT')
    # Over a quantified edge: every walk, with the vertices between its
    # steps, in path order, whichever way the edges point.
    for arrow, lo, hi in (('->', 1, 3), ('<-', 2, 2), ('-', 1, 2)):
        steps = collections.defaultdict(list)
        for k, (a, b, s) in knows.items():
            if arrow in ('->', '-'):
                steps[a].append((k, b))
            if arrow == '<-' or (arrow == '-' and a != b):
                steps[b].append((k, a))
        walks, frontier = [], [((v,), ()) for v in people]
        for length in range(1, hi + 1):
            frontier = [(nodes + (w,), edges + (k,)) for nodes, edges in frontier for k, w in steps[nodes[-1]]]
            if length >= lo:
                walks.extend(frontier)
        edge = {'->': '-[:knows]->', '<-': '<-[:knows]-', '-': '-[:knows]-'}[arrow]
        q = db.execute("MATCH p = (a:person)%s{%d,%d}(b) RETURN p, path_length(p), nodes(p), edges(p), b.id"
                       % (edge, lo, hi))
        want = []
        for nodes, edges in walks:
            elements = [nodes[0]]
            for k, v in zip(edges, nodes[1:]):
                elements += [k, v]
            want.append((j(*elements), len(edges), j(*nodes), j(*edges), nodes[-1]))
        check(sorted_rows(q), sorted_rows(want), ('a path over a quantified edge', arrow, lo, hi))
    q = db.execute("MATCH p = (a:person)-[:knows]->(b)-[:knows]->{1,2}(c) RETURN length(p), p")
    want = []
    for k, (a, b, s) in knows.items():
        for k2, (x, y, t) in knows.items():
            if x == b:
                want.append((2, j(a, k, b, k2, y)))
                want += [(3, j(a, k, b, k2, y, k3, z)) for k3, (u, z, r) in knows.items() if u == y]
    check(sorted_rows(q), sorted_rows(want), 'a path of a quantified edge after another')
    start = min(people)
    q = db.execute("MATCH p = (a:person {id: %d})-[:knows]->{2}(b) RETURN edges(p)" % start)
    check(sorted_rows(q), sorted_rows([(j(k, k2),) for k, (a, b, s) in knows.items() if a == start
                                       for k2, (x, y, t) in knows.items() if x == b]),
          'a quantified path from one vertex')


def path_searches(db, rng, people, knows):
    """Path modes (WALK, TRAIL, SIMPLE, ACYCLIC) and searches (ALL, ANY k,
    ANY SHORTEST, ALL SHORTEST, SHORTEST k, SHORTEST k GROUPS) over a
    quantified edge in each direction, against the model's walks: each
    pair of end vertices keeps the paths its search keeps."""
    j = lambda *keys: '[' + ','.join(str(k) for k in keys) + ']'
    for arrow in ('->', '<-', '-'):
        steps = collections.defaultdict(list)
        for k, (a, b, s) in knows.items():
            if arrow in ('->', '-'):
                steps[a].append((k, b))
            if arrow == '<-' or (arrow == '-' and a != b):
                steps[b].append((k, a))
        lo, hi = rng.choice(((1, 2), (1, 3), (2, 3)))
        walks, frontier = [], [((v,), ()) for v in people]
        for length in range(1, hi + 1):
            frontier = [(nodes + (w,), edges + (k,)) for nodes, edges in frontier for k, w in steps[nodes[-1]]]
            if length >= lo:
                walks.extend(frontier)
        modes = {'WALK': lambda n, e: True,
                 'TRAIL': lambda n, e: len(set(e)) == len(e),
                 'ACYCLIC': lambda n, e: len(set(n)) == len(n),
                 'SIMPLE': lambda n, e: len(set(n[:-1])) == len(n) - 1 and len(set(n[1:])) == len(n) - 1}
        edge = {'->': '-[:knows]->', '<-': '<-[:knows]-', '-': '-[:knows]-'}[arrow]
        for mode, keeps in modes.items():
            paths = [(n, e) for n, e in walks if keeps(n, e)]
            text = lambda n, e: j(*[x for pair in zip(n, e + (None,)) for x in pair if x is not None])
            pairs = collections.defaultdict(list)
            for n, e in paths:
                pairs[(n[0], n[-1])].append((len(e), text(n, e)))
            query = "MATCH %s p = (a:person)%s{%d,%d}(b) RETURN a.id, b.id, path_length(p), p" % (mode, edge, lo, hi)
            grouped = ("MATCH SHORTEST %d " + mode +
                       " GROUPS p = (a:person)%s{%d,%d}(b) RETURN a.id, b.id, path_length(p), p")
            got = db.execute(query)
            check(sorted(got), sorted((n[0], n[-1], len(e), text(n, e)) for n, e in paths), ('a mode', arrow, mode))
            got = db.execute(query.replace("MATCH ", "MATCH ALL SHORTEST "))
            want = []
            for (a, b), found in pairs.items():
                least = min(f[0] for f in found)
                want += [(a, b, f[0], f[1]) for f in found if f[0] == least]
            check(sorted(got), sorted(want), ('all shortest', arrow, mode))
            for k in (1, 2):
                got = db.execute(grouped % (k, edge, lo, hi))
                want = []
                for (a, b), found in pairs.items():
                    lengths = sorted(set(f[0] for f in found))[:k]
                    want += [(a, b, f[0], f[1]) for f in found if f[0] in lengths]
                check(sorted(got), sorted(want), ('shortest groups', arrow, mode, k))
            for prefix, k in (("ANY SHORTEST", 1), ("SHORTEST 1", 1), ("SHORTEST 2", 2), ("ANY 2", 2), ("ANY", 1)):
                got = db.execute(query.replace("MATCH ", "MATCH %s " % prefix))
                kept = collections.defaultdict(list)
                for a, b, length, p in got:
                    kept[(a, b)].append((length, p))
                check(sorted(kept), sorted(pairs), ('a row for each pair', prefix, arrow, mode))
                for pair, rows in kept.items():
                    found = pairs[pair]
                    check(len(rows), min(k, len(found)), ('paths kept', prefix, arrow, mode))
                    check(len(set(rows)), len(rows), ('each path once', prefix, arrow, mode))
                    check(all(r in found for r in rows), True, ('paths of the pair', prefix, arrow, mode))
                    if "SHORTEST" in prefix:
                        check(sorted(r[0] for r in rows), sorted(f[0] for f in found)[:k],
                              ('the shortest kept', prefix, arrow, mode))
    # ANY over one edge, the edge read: one of each pair's edges.
    got = db.execute("MATCH ANY (a:person)-[e:knows]->(b) RETURN a.id, b.id, e.id")
    ends = collections.defaultdict(set)
    for k, (a, b, s) in knows.items():
        ends[(a, b)].add(k)
    check(sorted(r[:2] for r in got), sorted(ends), 'any edge: a row for each pair')
    check(all(r[2] in ends[(r[0], r[1])] for r in got), True, 'any edge: an edge of the pair')
    # SQL/PGQ's form, and the prefix before the path's variable.
    q = db.execute("SELECT a, b, n FROM GRAPH_TABLE (world MATCH ALL SHORTEST TRAIL PATHS "
                   "(x IS person)-[e IS knows]->{1,2}(y IS person) COLUMNS (x.id AS a, y.id AS b, x.name AS n)) g")
    q2 = db.execute("MATCH ALL SHORTEST TRAIL PATHS (x:person)-[:knows]->{1,2}(y) RETURN x.id, y.id, x.name")
    check(sorted(q), sorted(q2), 'SQL/PGQ and GQL alike')
    # Over label alternatives whose arms end at different pairs of vertices,
    # each arm's search is the search.
    q = db.execute("MATCH ALL SHORTEST (a)-[e]->(b) RETURN a.id, e.id, b.id")
    q2 = db.execute("MATCH ALL SHORTEST (a)-[e:knows]->(b) RETURN a.id, e.id, b.id")
    q3 = db.execute("MATCH ALL SHORTEST (a)-[e:lives]->(b) RETURN a.id, e.id, b.id")
    check(sorted(q), sorted(q2 + q3), 'a search over label alternatives')
    for sql, part in (("MATCH TRAIL (a:person)-[:knows]->{1,}(b) RETURN b", "upper bound"),
                      ("MATCH SHORTEST (a:person)-[:knows]->{1,2}(b) RETURN b", "number of paths, or GROUP"),
                      ("MATCH ANY 2 SHORTEST (a:person)-[:knows]->{1,2}(b) RETURN b", "takes no number"),
                      ("MATCH SHORTEST 0 (a:person)-[:knows]->{1,2}(b) RETURN b", "1 to 1000000"),
                      ("MATCH ANY SHORTEST (a:person)-[e]-(m)-[f]-(b:person) RETURN b", "needs the labels written"),
                      ("MATCH ANY p = (a:person)-[:knows]->{1,}(b) RETURN p", "bound it")):
        failure(db, sql, part, ('refused', sql))


def chained(db, people, cities, knows, lives):
    """NEXT: the part before's RETURN is the next part's input, an element
    joined on its key, a value read by name."""
    name = {i: n for i, (n, a) in people.items()}
    age = {i: a for i, (n, a) in people.items()}
    where = {w: c for w, c in lives.values()}
    sorted_rows = lambda rows: sorted(rows, key=repr)
    q = db.execute("MATCH (a:person) WHERE a.age > 40 RETURN a NEXT MATCH (a)-[:knows]->(b) RETURN a.name, b.name")
    check(sorted_rows(q), sorted_rows([(name[a], name[b]) for a, b, s in knows.values() if age[a] > 40]),
          'next: an element joined on its key')
    q = db.execute("MATCH (a:person) RETURN a, a.age AS years NEXT MATCH (a)-[:lives]->(c) RETURN a.name, c.name, years")
    check(sorted_rows(q), sorted_rows([(name[p], cities[c], age[p]) for p, c in where.items()]), 'next: a value')
    check(db.execute("MATCH (a:person) RETURN count(*) AS n NEXT RETURN n * 2 AS twice"), [(2 * len(people),)],
          'next after an aggregate')
    q = db.execute("MATCH (a:person) RETURN a NEXT OPTIONAL MATCH (a)-[:lives]->(c) RETURN a.name, c.name")
    check(sorted_rows(q), sorted_rows([(name[p], cities[where[p]] if p in where else None) for p in people]),
          'next: OPTIONAL MATCH keeps the input')
    q = db.execute("MATCH (a:person) RETURN a NEXT RETURN a.name, a")
    check(sorted_rows(q), sorted_rows([(name[p], p) for p in people]), 'next: a property of the input alone')
    q = db.execute("MATCH (a)-[:knows]->(b) RETURN b NEXT MATCH (b)-[:knows]->(c) RETURN b, c NEXT RETURN count(*)")
    check(q, [(sum(1 for a, b, s in knows.values() for x, y, t in knows.values() if x == b),)], 'two NEXTs')
    q = db.execute("MATCH (a:person) WHERE a.age > ? RETURN a NEXT FILTER a.age < ? RETURN a.name", (30, 50))
    check(sorted_rows(q), sorted_rows([(name[p],) for p in people if 30 < age[p] < 50]), 'next: ? in each part')
    q = db.execute("MATCH (a:person) RETURN a.name AS who, a.age AS years NEXT FILTER years > $min RETURN who",
                   {'min': 40})
    check(sorted_rows(q), sorted_rows([(name[p],) for p in people if age[p] > 40]), 'next: FILTER on a value')
    # A null an OPTIONAL MATCH returned before NEXT stays a row, its
    # properties null; an edge is read again between its ends.
    q = db.execute("MATCH (a:person) OPTIONAL MATCH (a)-[:lives]->(c) RETURN a, c NEXT RETURN a, c.name")
    check(sorted_rows(q), sorted_rows([(p, cities[where[p]] if p in where else None) for p in people]),
          'next: a null element returned before')
    q = db.execute("MATCH ()-[e:knows]->() RETURN e NEXT RETURN e, e.since")
    check(sorted_rows(q), sorted_rows([(k, s) for k, (a, b, s) in knows.items()]), 'next: an edge returned before')
    q = db.execute("MATCH (a:person) OPTIONAL MATCH (a)-[e:knows]->() RETURN a, e NEXT RETURN a, e, e.since")
    want = [(a, k, s) for k, (a, b, s) in knows.items()]
    want += [(p, None, None) for p in people if not any(a == p for a, b, s in knows.values())]
    check(sorted_rows(q), sorted_rows(want), 'next: a null edge returned before')


def labels(db, people, cities, knows, lives):
    """Label expressions and missing labels: every definition that fits,
    as a UNION ALL of the path's arms, a property its label lacks NULL."""
    name = {i: n for i, (n, a) in people.items()}
    name.update(cities)
    age = {i: a for i, (n, a) in people.items()}
    sorted_rows = lambda rows: sorted(rows, key=repr)
    vertices = len(people) + len(cities)
    for text in ("MATCH (n) RETURN count(*)", "MATCH (n:%) RETURN count(*)", "MATCH (n:person|city) RETURN count(*)",
                 "MATCH (n IS city|person) RETURN count(*)", "MATCH (n:(person|city)&%) RETURN count(*)"):
        check(db.execute(text), [(vertices,)], text)
    check(db.execute("MATCH (n:!person) RETURN count(*)"), [(len(cities),)], 'negation')
    check(db.execute("MATCH (n:!person&!city) RETURN count(*)"), [(0,)], 'nothing left')
    check(sorted_rows(db.execute("MATCH (n:person|city) RETURN n.name, n.age")),
          sorted_rows([(name[i], age.get(i)) for i in name]), 'property only one label has')
    check(db.execute("MATCH (a)-[e]->(b) RETURN count(*)"), [(len(knows) + len(lives),)], 'any edge')
    check(db.execute("MATCH (a)-[e:knows|lives]->(b) RETURN count(*)"), [(len(knows) + len(lives),)], 'two edges')
    check(db.execute("MATCH (a)<-[e]-(b) RETURN count(*)"), [(len(knows) + len(lives),)], 'any edge reversed')
    edges = [(a, b) for a, b, s in knows.values()] + list(lives.values())
    check(sorted_rows(db.execute("MATCH (a)-[]->(b) RETURN a.name, b.name")),
          sorted_rows([(name[a], name[b]) for a, b in edges]), 'endpoints of any edge')
    q = db.execute("MATCH (a:person)-[e]->(b) WHERE b.age > 30 RETURN a.name, b.name")
    check(sorted_rows(q), sorted_rows([(name[a], name[b]) for a, b, s in knows.values() if age[b] > 30]),
          'a filter on a property one label lacks')
    for target in list(cities)[:2] + list(people)[:2]:
        check(db.execute("MATCH (n) WHERE n.name = ? RETURN n", (name[target],)),
              [(i,) for i in sorted(name) if name[i] == name[target]], ('parameter over alternatives', target))
        check(db.execute("MATCH (n {name: ?}) RETURN n", (name[target],)),
              [(i,) for i in sorted(name) if name[i] == name[target]], ('property map over alternatives', target))
    # OPTIONAL MATCH keeps a row only when no alternative matches.
    out = collections.defaultdict(list)
    for a, b in edges:
        out[a].append(name[b])
    want = []
    for p in people:
        want += [(name[p], n) for n in out[p]] or [(name[p], None)]
    q = db.execute("MATCH (a:person) OPTIONAL MATCH (a)-[e]->(b) RETURN a.name, b.name")
    check(sorted_rows(q), sorted_rows(want), 'optional match over alternatives')
    where = {w: c for w, c in lives.values()}
    want = [(name[i], cities[where[i]] if i in where else None) for i in name]
    q = db.execute("MATCH (a) OPTIONAL MATCH (a)-[:lives]->(c) RETURN a.name, c.name")
    check(sorted_rows(q), sorted_rows(want), 'optional lives from any vertex')
    # A shared variable is one element: its label in both paths.
    check(db.execute("MATCH (a:person), (a:city) RETURN count(*)"), [(0,)], 'two labels for one variable')
    q = db.execute("MATCH (x), (x)-[:knows]->(y) RETURN x.name, y.name")
    check(sorted_rows(q), sorted_rows([(name[a], name[b]) for a, b, s in knows.values()]), 'shared over arms')


def statements(db, rng, people, cities, knows, lives):
    """Several MATCH statements, OPTIONAL MATCH, FILTER, LET, RETURN * and
    composite queries."""
    name = {i: n for i, (n, a) in people.items()}
    age = {i: a for i, (n, a) in people.items()}
    where = collections.defaultdict(list)
    for w, c in lives.values():
        where[w].append(c)
    out = collections.defaultdict(list)
    for a, b, s in knows.values():
        out[a].append(b)
    rows = lambda q, *args: sorted(db.execute(q, *args), key=repr)
    want = lambda r: sorted(r, key=repr)
    q = rows("MATCH (a:person)-[:knows]->(b) MATCH (b)-[:lives]->(c) RETURN a.name, c.name")
    check(q, want([(name[a], cities[c]) for a, b, s in knows.values() for c in where[b]]), 'two MATCH')
    limit, avoid = rng.randint(20, 60), rng.choice(list(cities.values()))
    q = rows("MATCH (a:person) WHERE a.age > ? MATCH (a)-[:lives]->(c) WHERE c.name <> ? RETURN a.name, c.name",
             (limit, avoid))
    check(q, want([(name[p], cities[c]) for p in people if age[p] > limit for c in where[p] if cities[c] != avoid]),
          'two MATCH with WHERE')
    q = rows("MATCH (a:person) OPTIONAL MATCH (a)-[:lives]->(c) RETURN a.name, c.name")
    check(q, want([(name[p], cities[c]) for p in people for c in where[p]] +
                  [(name[p], None) for p in people if not where[p]]), 'optional')
    city = rng.choice(list(cities.values()))
    q = rows("MATCH (a:person) OPTIONAL MATCH (a)-[:lives]->(c) WHERE c.name = '%s' RETURN a.name, c.name" % city)
    hit = {p: [c for c in where[p] if cities[c] == city] for p in people}
    check(q, want([(name[p], cities[c]) for p in people for c in hit[p]] +
                  [(name[p], None) for p in people if not hit[p]]), 'optional with WHERE')
    q = rows("MATCH (a:person) OPTIONAL MATCH (a)-[:knows]->(b) OPTIONAL MATCH (b)-[:lives]->(c) "
             "RETURN a.name, b.name, c.name")
    expected = []
    for p in people:
        if not out[p]:
            expected.append((name[p], None, None))
        for b in out[p]:
            expected.extend([(name[p], name[b], cities[c]) for c in where[b]] or [(name[p], name[b], None)])
    check(q, want(expected), 'optional after optional')
    # Several paths in one OPTIONAL MATCH: all of them, or a row of nulls.
    q = rows("MATCH (a:person) OPTIONAL MATCH (a)-[:knows]->(b), (b)-[:lives]->(c) RETURN a.name, b.name, c.name")
    expected = []
    for p in people:
        found = [(name[p], name[b], cities[c]) for b in out[p] for c in where[b]]
        expected.extend(found or [(name[p], None, None)])
    check(q, want(expected), 'several optional paths')
    q = rows("MATCH (a:person) OPTIONAL MATCH (a)-[:knows]->(b), (a)-[:lives]->(c) WHERE c.name <> '%s' "
             "RETURN a.name, b.name, c.name" % city)
    expected = []
    for p in people:
        found = [(name[p], name[b], cities[c]) for b in out[p] for c in where[p] if cities[c] != city]
        expected.extend(found or [(name[p], None, None)])
    check(q, want(expected), 'several optional paths with WHERE')
    q = rows("MATCH (a:person) OPTIONAL MATCH (a)-[:knows]->(b), (b)-[:knows]->(d), (d)-[:lives]->(c) "
             "RETURN a.name, count(c) AS n GROUP BY a.name")
    count = collections.Counter()
    for p in people:
        count[name[p]] += sum(len(where[d]) for b in out[p] for d in out[b])
    check(q, want([(n, k) for n, k in count.items()]), 'three optional paths, counted')
    q = rows("MATCH (a:person) OPTIONAL MATCH (a)-[:lives]->(c) MATCH (a)-[:knows]->(b) RETURN a.name, c.name, b.name")
    check(q, want([(name[p], cities[c] if c is not None else None, name[b]) for p in people
                   for c in (where[p] or [None]) for b in out[p]]), 'MATCH after OPTIONAL MATCH')
    q = rows("MATCH (a:person) OPTIONAL MATCH (a)-[:lives]->(c) FILTER c.name IS NULL RETURN a.name")
    check(q, want([(name[p],) for p in people if not where[p]]), 'FILTER after OPTIONAL MATCH')
    q = rows("MATCH (a:person) FILTER WHERE a.age > %d RETURN a.name" % limit)
    check(q, want([(name[p],) for p in people if age[p] > limit]), 'FILTER')
    q = rows("MATCH (a:person) LET y = a.age + 1, z = y * 2 FILTER z > %d RETURN a.name, y, z" % (2 * limit))
    check(q, want([(name[p], age[p] + 1, 2 * (age[p] + 1)) for p in people if 2 * (age[p] + 1) > 2 * limit]), 'LET')
    q = rows("MATCH (a:person)-[e:knows]->(b) RETURN *")
    check(q, want([(a, k, b) for k, (a, b, s) in knows.items()]), 'RETURN *')
    older = lambda limit: {name[p] for p in people if age[p] > limit}
    has_city = {name[p] for p in people if where[p]}
    knows_any = {name[a] for a, b, s in knows.values()}
    q = rows("MATCH (a:person) WHERE a.age > ? RETURN a.name UNION MATCH (a:person)-[:lives]->(c) RETURN a.name",
             (limit,))
    check(q, want([(n,) for n in older(limit) | has_city]), 'UNION')
    q = rows("MATCH (a:person) WHERE a.age > ? RETURN a.name UNION ALL MATCH (a:person)-[:lives]->(c) RETURN a.name",
             (limit,))
    check(q, want([(n,) for n in older(limit)] + [(name[w],) for w, c in lives.values()]), 'UNION ALL')
    q = rows("MATCH (a:person) RETURN a.name EXCEPT MATCH (a:person)-[:knows]->(b) RETURN a.name")
    check(q, want([(n,) for n in set(name.values()) - knows_any]), 'EXCEPT')
    q = rows("MATCH (a:person)-[:lives]->(c) RETURN a.name INTERSECT MATCH (a:person)-[:knows]->(b) RETURN a.name")
    check(q, want([(n,) for n in has_city & knows_any]), 'INTERSECT')
    q = rows("MATCH (a:person) WHERE a.age > ? RETURN a.name OTHERWISE MATCH (c:city) RETURN c.name", (limit,))
    check(q, want([(n,) for n in older(limit)] or [(n,) for n in cities.values()]), 'OTHERWISE')
    q = rows("MATCH (a:person) WHERE a.age > 1000 RETURN a.name OTHERWISE MATCH (c:city) RETURN c.name")
    check(q, want([(n,) for n in cities.values()]), 'OTHERWISE when empty')
    q = rows("MATCH (a:person) RETURN a.name UNION MATCH (c:city) RETURN c.name EXCEPT "
             "MATCH (a:person) WHERE a.age > ? RETURN a.name", (limit,))
    check(q, want([(n,) for n in (set(name.values()) | set(cities.values())) - older(limit)]), 'from the left')


def lone_vertices():
    """A label no edge touches, and a graph of vertices alone: matched from
    the vertex's own definition, dumped and read back."""
    with dsadb.connect() as db:
        for sql in ("CREATE TABLE item (id INTEGER PRIMARY KEY, name TEXT, size INTEGER)",
                    "INSERT INTO item VALUES (1, 'a', 3), (2, 'b', 5), (3, 'c', 5)",
                    "CREATE PROPERTY GRAPH shelf VERTEX TABLES (item KEY (id) LABEL thing PROPERTIES (name, size))"):
            db.execute(sql)
        check(db.execute("MATCH (n) RETURN count(*)"), [(3,)], 'vertices alone counted')
        check(db.execute("MATCH (n:thing WHERE n.size = 5) RETURN n.name ORDER BY 1"), [('b',), ('c',)],
              'a filter on a vertex alone')
        check(db.execute("MATCH (n:thing {name: ?}) RETURN n", ('c',)), [(3,)], 'a property map')
        check(sorted(db.execute("SELECT s FROM GRAPH_TABLE (shelf MATCH (x IS thing) COLUMNS (x.size AS s)) g")),
              [(3,), (5,), (5,)], 'GRAPH_TABLE over a graph without edges')
        text = db.dump()
        check('CREATE PROPERTY GRAPH "shelf"' in text and 'EDGE TABLES' not in text, True, 'dumped without edges')
        db.execute("CREATE TABLE tag (id INTEGER PRIMARY KEY, word TEXT)")
        db.execute("CREATE TABLE near (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER)")
        db.execute("INSERT INTO tag VALUES (7, 'red'), (8, 'blue')")
        db.execute("INSERT INTO near VALUES (1, 1, 2)")
        db.execute("""CREATE PROPERTY GRAPH store VERTEX TABLES (item KEY (id) LABEL thing PROPERTIES (name),
                      tag KEY (id) LABEL tag PROPERTIES (word))
                      EDGE TABLES (near KEY (id) SOURCE KEY (a) REFERENCES item (id)
                                   DESTINATION KEY (b) REFERENCES item (id) LABEL near)""")
        check(db.execute("USE store MATCH (t:tag) RETURN t.word ORDER BY 1"), [('blue',), ('red',)],
              'a label no edge touches')
        check(db.execute("USE store MATCH (n) RETURN count(*)"), [(5,)], 'every vertex of both labels')
        failure(db, "ALTER TABLE tag RENAME COLUMN word TO term", "property graph", 'a graph keeps its columns')
        db.execute("DROP PROPERTY GRAPH store")
        q = "SELECT word FROM GRAPH_TABLE (store MATCH (t IS tag) COLUMNS (t.word AS word)) g"
        failure(db, q, "", 'the graph dropped')


def basics():
    with dsadb.connect() as db:
        failure(db, "MATCH (a)-[e]->(b) RETURN a", "no property graph", 'no graph')
        people, cities, knows, lives = build(db, random.Random(5))
        plan = db.execute("EXPLAIN MATCH (a:person)-[:knows]->(b) RETURN b.name")[0][0]
        check('MATERIALIZE gql_p0' in plan, True, 'explain')
        failure(db, "MATCH (a:nobody) RETURN a", "unknown vertex label", 'unknown label')
        check(db.execute("MATCH (a:person&city) RETURN a"), [], 'no label fits')
        check(db.execute("MATCH (a:person&city) RETURN count(*)"), [(0,)], 'no label fits, counted')
        failure(db, "MATCH (a:person|nobody) RETURN a", "unknown vertex label", 'unknown label in an expression')
        failure(db, "MATCH (a:(person|city) RETURN a", "expected )", 'unbalanced label expression')
        check(db.execute("MATCH (a:person) WHERE a.name = $n RETURN count(*)", {'n': 'p1'}), [(1,)],
              'dollar parameter')
        failure(db, "MATCH (a:person) RETURN a MATCH (b) RETURN b", "unexpected text", 'two statements')
        failure(db, "OPTIONAL MATCH (a:person) RETURN a", "follows a MATCH", 'optional first')
        failure(db, "MATCH (a:person) OPTIONAL MATCH (a)-[:knows]->(b), RETURN a",
                "expected", 'an optional path missing')
        failure(db, "MATCH (a:person) NEXT MATCH (b:city) RETURN b", "NEXT follows a RETURN", 'next without RETURN')
        failure(db, "MATCH (a:person) RETURN a NEXT SET a.age = 1 NEXT RETURN a", "no NEXT after",
                'NEXT after a change')
        failure(db, "MATCH (a:person) RETURN a.age AS n NEXT SET n.age = 1", "does not bind", 'a value changed')
        failure(db, "MATCH (a:person) RETURN a.age AS a NEXT MATCH (a:person) RETURN a", "value", 'value as element')
        failure(db, "MATCH (a:person) LET x = ? RETURN x", "literal in LET", 'parameter in LET', (1,))
        failure(db, "MATCH (a:person) LET a = 1 RETURN a", "already bound", 'LET over a variable')
        failure(db, "MATCH (a:person) RETURN a UNION MATCH (a:person) DELETE a", "not changes", 'change in a union')
        check(db.execute("MATCH (a:person) MATCH (b:city) RETURN count(*)"), [(len(people) * len(cities),)],
              'two MATCH without a shared variable')
        failure(db, "MATCH p = ANY (a:person)-[:knows]->{1,}(b) RETURN p", "bound it",
                'a path value of MATCH ANY of unbounded length')
        failure(db, "MATCH a = (a:person) RETURN a", "names an element", 'path variable named as an element')
        failure(db, "MATCH (a:person)-[e:knows]->*(b) RETURN a", "{m,n}", 'star quantifier')
        failure(db, "MATCH (a:person {name: ?}) RETURN ?, a.name", "change order", 'parameter in RETURN', ('p1', 1))
        failure(db, "MATCH (a)-[e]->(b) SET a.name = 'x'", "one label", 'change over label alternatives')
        check(db.execute("USE world MATCH (c:city) RETURN count(*)"), [(len(cities),)], 'use')
        # SQL/PGQ takes a vertex alone too.
        check(sorted(db.execute("SELECT n FROM GRAPH_TABLE (world MATCH (c IS city) COLUMNS (c.name AS n)) g")),
              sorted((n,) for n in cities.values()), 'vertex alone')
        check(db.execute("SELECT n FROM GRAPH_TABLE (world MATCH (c IS person WHERE c.name = 'p2') "
                         "COLUMNS (c.age AS n)) g"), [(people[2][1],)], 'vertex alone with a filter')
        check(db.execute("USE world MATCH (a:person {name: 'p1', age: ?}) RETURN a.name", (people[1][1],)),
              [('p1',)], 'two pairs')
        # USE with another statement is still MySQL's USE.
        failure(db, "USE elsewhere", "", 'mysql use')
        db.execute("CREATE PROPERTY GRAPH second VERTEX TABLES (person KEY (id) LABEL person) EDGE TABLES "
                   "(knows KEY (id) SOURCE KEY (a) REFERENCES person (id) DESTINATION KEY (b) REFERENCES person (id) "
                   "LABEL knows)")
        failure(db, "MATCH (a:person) RETURN a", "USE graph", 'two graphs')
        check(len(db.execute("USE second MATCH (a)-[:knows]->(b) RETURN a")), len(knows), 'second graph')
        # A row policy applies to GQL as to GRAPH_TABLE.
        for sql in ("CREATE ROLE reader", "GRANT SELECT ON person TO reader", "GRANT SELECT ON knows TO reader",
                    "GRANT SELECT ON city TO reader", "GRANT SELECT ON lives TO reader",
                    "ALTER TABLE person ENABLE ROW LEVEL SECURITY", "CREATE POLICY young ON person USING (age < 40)",
                    "SET SESSION AUTHORIZATION reader"):
            db.execute(sql)
        q = db.execute("USE world MATCH (a)-[:knows]->(b) RETURN a.name, b.name")
        want = db.execute("SELECT a, b FROM GRAPH_TABLE (world MATCH (x IS person)-[e IS knows]->(y IS person) "
                          "COLUMNS (x.name AS a, y.name AS b)) g")
        check(sorted(q), sorted(want), 'policy')
        check(all(people[i][1] < 40 for i in people if any(people[i][0] == r[0] for r in q)), True, 'policy filters')


def column_names(shell):
    """Result columns are named as GQL writes them (read through the shell)."""
    import subprocess
    script = ("CREATE TABLE person (id INTEGER PRIMARY KEY, name TEXT, age INTEGER);\n"
              "CREATE TABLE city (id INTEGER PRIMARY KEY, name TEXT);\n"
              "CREATE TABLE knows (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, since INTEGER);\n"
              "CREATE TABLE lives (id INTEGER PRIMARY KEY, who INTEGER, place INTEGER);\n"
              "INSERT INTO person VALUES (1, 'ann', 30), (2, 'bob', 40);\n"
              "INSERT INTO knows VALUES (10, 1, 2, 2001);\n" + " ".join(GRAPH.split()) + ";\n"
              "MATCH (a:person)-[e:knows]->(b) RETURN a.name, b, e.since AS year;\n")
    out = subprocess.run([shell], input=script.encode(), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         timeout=60).stdout.decode()
    lines = out.strip().splitlines()
    check(lines[-2:], ['a.name\tb\tyear', 'ann\t2\t2001'], 'column names')


basics()
lone_vertices()
if len(sys.argv) > 2:
    column_names(sys.argv[2])
for seed in range(12):
    rng = random.Random(seed)
    with dsadb.connect() as db:
        graph = build(db, rng)
        oracle(db, rng, *graph)
        statements(db, rng, *graph)
print("GQL: %d checks passed" % checks)
