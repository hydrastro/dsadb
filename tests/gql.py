"""GQL linear queries (MATCH ... RETURN) against a Python oracle on random
graphs of two vertex labels and two edge labels: labels written as : or
IS and inferred, property maps, vertex WHERE, edges in each direction,
quantified and ANY paths, several path patterns joined on shared
variables, RETURN with DISTINCT, aliases, aggregates and GROUP BY, ORDER
BY, SKIP/OFFSET and LIMIT, bare element variables, ? parameters, EXPLAIN,
column names, a row policy, and the errors for what is not supported."""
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


def basics():
    with dsadb.connect() as db:
        failure(db, "MATCH (a)-[e]->(b) RETURN a", "no property graph", 'no graph')
        people, cities, knows, lives = build(db, random.Random(5))
        plan = db.execute("EXPLAIN MATCH (a:person)-[:knows]->(b) RETURN b.name")[0][0]
        check('MATERIALIZE gql_p0' in plan, True, 'explain')
        failure(db, "MATCH (a:nobody) RETURN a", "unknown vertex label", 'unknown label')
        failure(db, "MATCH (a:person&city) RETURN a", "label expressions", 'label expression')
        failure(db, "MATCH (a:person) RETURN *", "RETURN *", 'return star')
        failure(db, "MATCH (a:person) WHERE a.name = $n RETURN a", "$name", 'dollar parameter')
        failure(db, "MATCH (a:person) RETURN a MATCH (b) RETURN b", "unexpected text", 'two statements')
        failure(db, "MATCH (a:person) MATCH (b:city) RETURN a", "one MATCH", 'two MATCH')
        failure(db, "MATCH p = (a:person) RETURN a", "path variables", 'path variable')
        failure(db, "MATCH (a:person)-[e:knows]->*(b) RETURN a", "{m,n}", 'star quantifier')
        failure(db, "MATCH (a:person {name: ?}) RETURN ?, a.name", "change order", 'parameter in RETURN', ('p1', 1))
        failure(db, "MATCH (a)-[e]->(b) RETURN a", "label", 'no labels to infer')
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
if len(sys.argv) > 2:
    column_names(sys.argv[2])
for seed in range(12):
    rng = random.Random(seed)
    with dsadb.connect() as db:
        oracle(db, rng, *build(db, rng))
print("GQL: %d checks passed" % checks)
