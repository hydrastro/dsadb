"""GQL's graph types and the graphs made of them: CREATE GRAPH TYPE (a
specification, LIKE a graph, AS COPY OF a type; OR REPLACE, IF NOT
EXISTS), DROP GRAPH TYPE, CREATE GRAPH (TYPED or :: a type, an inline
type, LIKE a graph; OR REPLACE, IF NOT EXISTS) and DROP GRAPH, the node
and edge type forms (patterns and phrases), GQL's value types, their
errors, a graph of random rows written and read through GQL against a
Python model, a rollback, DROP GRAPH of a graph SQL defined (its tables
stay), prepared statements across the changes, and a dump replayed into
another database.

Usage: gql_graph_types.py MODULE CLI"""
import collections
import importlib.util
import os
import random
import subprocess
import sys
import tempfile

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
CLI = sys.argv[2]
checks = 0


def check(got, want, label):
    global checks
    if got != want:
        raise AssertionError((label, got, want))
    checks += 1


def failure(db, sql, state, label, args=()):
    global checks
    try:
        db.execute(sql, args)
    except dsadb.Error as error:
        if error.sqlstate != state:
            raise AssertionError((label, error.sqlstate, str(error)))
        checks += 1
        return
    raise AssertionError((label, 'accepted'))


def tables(db, prefix):
    return [r[0] for r in db.execute("SELECT table_name FROM information_schema.tables WHERE table_name LIKE ? "
                                     "ORDER BY 1", (prefix + '%',))]


def columns(db, table):
    return db.execute("SELECT column_name, data_type, is_nullable FROM information_schema.columns "
                      "WHERE table_name = ? ORDER BY ordinal_position", (table,))


SOCIAL = """{ (p :Person {name STRING NOT NULL, age INT, born DATE}),
              (c :City {name STRING, pop INT64}),
              (p)-[:Knows {since INT}]->(p),
              (p)-[:LivesIn]->(c) }"""


def forms():
    """Each way to write a type and make a graph, and what it makes."""
    db = dsadb.connect()
    db.execute("CREATE GRAPH social " + SOCIAL)
    check(tables(db, 'social'), ['social_city', 'social_knows', 'social_livesin', 'social_person'], 'tables')
    check(columns(db, 'social_person'),
          [('id', 'integer', 'NO'), ('name', 'text', 'NO'), ('age', 'integer', 'YES'), ('born', 'date', 'YES')],
          'a node type\'s columns')
    check(columns(db, 'social_knows'),
          [('id', 'integer', 'NO'), ('source', 'integer', 'NO'), ('destination', 'integer', 'NO'),
           ('since', 'integer', 'YES')], 'an edge type\'s columns')
    check([r[1] for r in columns(db, 'social_city')], ['integer', 'text', 'bigint'], 'INT64 is BIGINT')
    # Phrases, names, aliases and CONNECTING.
    db.execute("CREATE GRAPH TYPE roads AS { NODE TYPE Place LABEL Place {name STRING, x FLOAT, y FLOAT64} AS pl, "
               "NODE Depot {opened ZONED DATETIME}, "
               "DIRECTED EDGE TYPE Road LABEL Road {km FLOAT NOT NULL} CONNECTING (pl TO pl), "
               "EDGE Serves CONNECTING (Depot -> pl), "
               "(:Place)<-[:Feeds {tons DECIMAL(8,2)}]-(:Depot) }")
    db.execute("CREATE GRAPH net :: roads")
    check(tables(db, 'net'), ['net_depot', 'net_feeds', 'net_place', 'net_road', 'net_serves'], 'a named type')
    check([r[1] for r in columns(db, 'net_place')], ['integer', 'text', 'double precision', 'double precision'],
          'FLOAT and FLOAT64')
    check([r[1] for r in columns(db, 'net_depot')], ['integer', 'timestamp with time zone'], 'ZONED DATETIME')
    check([r[1] for r in columns(db, 'net_feeds')], ['integer', 'integer', 'integer', 'decimal'], 'an SQL type')
    db.execute("USE net INSERT (a:Place {name: 'a', x: 1.5}), (d:Depot), (d)-[:Feeds {tons: 2.5}]->(a)")
    check(db.execute("USE net MATCH (d:Depot)-[f:Feeds]->(p:Place) RETURN p.name, f.tons"), [('a', 2.5)],
          'a left-pointing edge type runs from its second end')
    db.execute("CREATE GRAPH net2 TYPED roads")
    db.execute("CREATE PROPERTY GRAPH net3 :: roads")
    db.execute("CREATE GRAPH net4 LIKE net")
    for g in ('net2', 'net3', 'net4'):
        check([t[len(g):] for t in tables(db, g + '_')], ['_depot', '_feeds', '_place', '_road', '_serves'], g)
    check(columns(db, 'net4_road'), columns(db, 'net_road'), 'LIKE a graph keeps its types')
    db.execute("CREATE GRAPH TYPE roads2 LIKE net")
    db.execute("CREATE GRAPH TYPE roads3 AS COPY OF roads2")
    db.execute("CREATE GRAPH net5 :: roads3")
    check(columns(db, 'net5_feeds'), columns(db, 'net_feeds'), 'COPY OF a type LIKE a graph')
    # IF NOT EXISTS and OR REPLACE, of graphs and types.
    db.execute("CREATE GRAPH IF NOT EXISTS net { (:Other) }")
    check(tables(db, 'net_other'), [], 'IF NOT EXISTS leaves the graph')
    db.execute("CREATE OR REPLACE GRAPH net2 { (:Spot {v INT}) }")
    check(tables(db, 'net2'), ['net2_spot'], 'OR REPLACE drops what the graph made')
    failure(db, "CREATE GRAPH net2 { (:Spot) }", '42710', 'a graph that is there')
    failure(db, "CREATE GRAPH TYPE roads { (:A) }", '42710', 'a type that is there')
    db.execute("CREATE GRAPH TYPE IF NOT EXISTS roads { (:A) }")
    db.execute("CREATE OR REPLACE GRAPH TYPE roads3 { (:A {v VARCHAR(10)}) }")
    db.execute("CREATE GRAPH g6 :: roads3")
    check(columns(db, 'g6_a'), [('id', 'integer', 'NO'), ('v', 'character varying', 'YES')], 'a replaced type')
    db.execute("DROP GRAPH TYPE roads3")
    failure(db, "DROP GRAPH TYPE roads3", '42704', 'a dropped type')
    db.execute("DROP GRAPH TYPE IF EXISTS roads3")
    failure(db, "CREATE GRAPH g7 :: roads3", '42704', 'an unknown type')
    check(tables(db, 'g6'), ['g6_a'], 'a graph outlives its type')
    # Keys a map leaves out are drawn from the key's sequence: edges and
    # RETURNs name the new elements by them.
    db.execute("USE social INSERT (a:Person {name: 'ann'})-[:Knows {since: 2001}]->(b:Person {name: 'bob'}), "
               "(a)-[:LivesIn]->(:City {name: 'rome'})")
    check(db.execute("USE social MATCH (a)-[e:Knows]->(b), (a)-[:LivesIn]->(c) RETURN a.name, e.since, b.name, "
                     "c.name"), [('ann', 2001, 'bob', 'rome')], 'new vertices joined by new edges')
    got = db.execute("USE social MATCH (a:Person {name: 'ann'}) INSERT (a)-[e:Knows {since: 2002}]->"
                     "(n:Person {name: 'cy'}) RETURN a, e, n, n.name, n.age")
    want = db.execute("USE social MATCH (a:Person {name: 'ann'})-[e:Knows {since: 2002}]->(n) "
                      "RETURN a, e, n, n.name, n.age")
    check((got, len(got)), (want, 1), 'a RETURN reads the keys drawn after a MATCH')
    got = db.execute("USE social MATCH (a:Person) WHERE a.name <> 'cy' INSERT (a)-[:LivesIn]->"
                     "(c:City {name: a.name || '-town'}) RETURN a.name, c, c.name ORDER BY a.name")
    check([(r[0], r[2]) for r in got], [('ann', 'ann-town'), ('bob', 'bob-town')], 'one drawn key for each binding')
    check(len(set(r[1] for r in got)), 2, 'keys drawn apart')
    check(db.execute("USE social INSERT (p:Person {name: 'dee'}) RETURN p.name"), [('dee',)],
          'INSERTs alone read their delta tables')
    failure(db, "USE social INSERT (a:Person {name: 'x'})-[:Knows]->(b:Person {name: 'y'}) RETURN a", '42601',
            'INSERTs alone with a RETURN take the keys their edges name')
    # The key: id, given or generated.
    db.execute("CREATE GRAPH keys { (:K {id INTEGER, v STRING}) }")
    db.execute("USE keys INSERT (:K {id: 50, v: 'given'}), (:K {v: 'made'})")
    check(sorted(db.execute("USE keys MATCH (k:K) RETURN k, k.id, k.v")), [(1, 1, 'made'), (50, 50, 'given')],
          'an id given and one made')
    for g in ('social', 'net', 'net2', 'net3', 'net4', 'net5', 'g6', 'keys'):
        db.execute("DROP GRAPH " + g)
    check(tables(db, 'net') + tables(db, 'social') + tables(db, 'g6') + tables(db, 'keys'), [], 'all dropped')
    db.close()


def errors():
    db = dsadb.connect()
    for sql, state in (("CREATE GRAPH x { }", '42601'),
                       ("CREATE GRAPH x { (a :A), (a)-[:E]->(b) }", '42704'),
                       ("CREATE GRAPH x { (a :A&B) }", '0A000'),
                       ("CREATE GRAPH x { (a :A {id STRING}) }", '42804'),
                       ("CREATE GRAPH x { (a :A), (a)-[:E {source INT}]->(a) }", '42710'),
                       ("CREATE GRAPH x { (a :A), (a)~[:E]~(a) }", '0A000'),
                       ("CREATE GRAPH x { (a :A), (a)-[:E]-(a) }", '0A000'),
                       ("CREATE GRAPH x ANY", '0A000'),
                       ("CREATE GRAPH x AS COPY OF y", '0A000'),
                       ("CREATE GRAPH x { (a :A {n INT, n INT}) }", '42701'),
                       ("CREATE GRAPH x { (a :A {%s}) }" % ", ".join("p%d INT" % i for i in range(9)), '54011'),
                       ("CREATE GRAPH x { %s }" % ", ".join("(:A%d)" % i for i in range(9)), '54011'),
                       ("CREATE GRAPH x { (:A), (:A) }", '42710'),
                       ("CREATE GRAPH x { (:A), (:A)-[:E]->(:A), (:A)-[:E]->(:A) }", '42710'),
                       ("CREATE GRAPH x { (:A), (:A)-[:A]->(:A) }", '42710'),
                       ("CREATE GRAPH x { (:A {n NOPE}) }", '42601'),
                       ("CREATE GRAPH x { (:A {n INT NOT}) }", '42601'),
                       ("CREATE GRAPH x { (:A) } extra", '42601'),
                       ("CREATE GRAPH x :: nope", '42704'),
                       ("CREATE GRAPH x LIKE nope", '42704'),
                       ("CREATE OR REPLACE GRAPH IF NOT EXISTS x { (:A) }", '42601'),
                       ("CREATE GRAPH TYPE t LIKE nope", '42704'),
                       ("CREATE GRAPH TYPE t AS COPY OF nope", '42704'),
                       ("CREATE GRAPH TYPE t { (:A", '42601'),
                       ("DROP GRAPH nope", '42704'),
                       ("DROP GRAPH TYPE nope", '42704'),
                       ("CREATE GRAPH %s { (:%s) }" % ('g' * 40, 'l' * 30), '42622')):
        failure(db, sql, state, sql)
    check(tables(db, 'x'), [], 'nothing made by a failure')
    db.execute("DROP GRAPH IF EXISTS nope")
    db.execute("DROP GRAPH TYPE IF EXISTS nope")
    db.close()


def model(rng):
    """Random rows written through GQL, read back against a model; a
    rollback; prepared statements across DROP and CREATE GRAPH."""
    db = dsadb.connect()
    db.execute("CREATE GRAPH TYPE st " + SOCIAL)
    db.execute("CREATE GRAPH s :: st")
    people, cities, knows, lives = {}, {}, {}, {}
    for i in range(1, rng.randint(5, 12)):
        name, age = 'p%d' % i, rng.choice([None, rng.randint(10, 80)])
        db.execute("USE s INSERT (:Person {name: ?, age: ?})", (name, age))
        people[i] = (name, age)
    for i in range(1, rng.randint(2, 5)):
        db.execute("USE s INSERT (:City {name: ?, pop: ?})", ('c%d' % i, rng.randint(1, 10 ** 10)))
        cities[i] = 'c%d' % i
    for _ in range(rng.randint(5, 30)):
        a, b = rng.choice(list(people)), rng.choice(list(people))
        since = rng.randint(1990, 2025)
        db.execute("USE s MATCH (a:Person {name: ?}), (b:Person {name: ?}) INSERT (a)-[:Knows {since: ?}]->(b)",
                   (people[a][0], people[b][0], since))
        knows[len(knows) + 1] = (a, b, since)
    for p in people:
        if rng.random() < 0.7:
            c = rng.choice(list(cities))
            db.execute("USE s MATCH (a:Person {name: ?}), (c:City {name: ?}) INSERT (a)-[:LivesIn]->(c)",
                       (people[p][0], cities[c]))
            lives[p] = c
    check(sorted(db.execute("USE s MATCH (p:Person) RETURN p, p.name, p.age")),
          sorted((i, n, a) for i, (n, a) in people.items()), 'people')
    check(sorted(db.execute("USE s MATCH (a)-[e:Knows]->(b) RETURN e, a.name, b.name, e.since")),
          sorted((k, people[a][0], people[b][0], s) for k, (a, b, s) in knows.items()), 'knows')
    check(sorted(db.execute("USE s MATCH (a:Person)-[:LivesIn]->(c) RETURN a.name, c.name")),
          sorted((people[p][0], cities[c]) for p, c in lives.items()), 'lives')
    out = collections.Counter(a for a, b, s in knows.values())
    check(sorted(db.execute("USE s MATCH (a:Person) OPTIONAL MATCH (a)-[e:Knows]->() "
                            "RETURN a.name, count(e) GROUP BY a.name")),
          sorted((people[p][0], out[p]) for p in people), 'counted')
    victim = rng.choice(list(people))
    if any(victim in (a, b) for a, b, s in knows.values()) or victim in lives:
        failure(db, "USE s MATCH (p:Person {name: ?}) DELETE p", 'G1001', 'a vertex with edges', (people[victim][0],))
    # An edge needs its ends: the tables refer to each other.
    failure(db, "INSERT INTO s_knows (source, destination) VALUES (999, 1)", '23503', 'a dangling edge')
    # A rollback undoes CREATE GRAPH whole.
    db.execute("BEGIN")
    db.execute("CREATE GRAPH r { (:R {v INT}) }")
    db.execute("USE r INSERT (:R {v: 1})")
    check(tables(db, 'r_'), ['r_r'], 'made in the transaction')
    db.execute("ROLLBACK")
    check(tables(db, 'r_'), [], 'rolled back')
    failure(db, "USE r MATCH (n) RETURN n", '42704', 'no graph after the rollback')
    # A prepared GQL statement prepares again when its graph changes.
    stmt = "USE s MATCH (p:Person) RETURN count(*)"
    check(db.execute(stmt), [(len(people),)], 'prepared')
    db.execute("CREATE OR REPLACE GRAPH s { (:Person {name STRING}) }")
    check(db.execute(stmt), [(0,)], 'prepared again after the graph changed')
    create = "CREATE GRAPH s2 :: st"
    db.execute(create)
    db.execute("DROP GRAPH s2")
    db.execute(create)
    failure(db, create, '42710', 'the same CREATE GRAPH, prepared again')
    db.execute("DROP GRAPH s")
    db.execute("DROP GRAPH s2")
    db.close()


def sql_graph():
    """DROP GRAPH of a graph SQL defined drops the definition alone."""
    db = dsadb.connect()
    for sql in ("CREATE TABLE person (id INTEGER PRIMARY KEY, name TEXT)",
                "CREATE TABLE knows (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER)",
                "INSERT INTO person VALUES (1, 'ann')",
                "CREATE PROPERTY GRAPH g VERTEX TABLES (person KEY (id) LABEL person PROPERTIES (name)) "
                "EDGE TABLES (knows KEY (id) SOURCE KEY (a) REFERENCES person (id) "
                "DESTINATION KEY (b) REFERENCES person (id) LABEL knows)"):
        db.execute(sql)
    db.execute("DROP GRAPH g")
    check(db.execute("SELECT name FROM person"), [('ann',)], 'its tables stay')
    failure(db, "USE g MATCH (n) RETURN n", '42704', 'the definition went')
    # CREATE PROPERTY GRAPH ... VERTEX TABLES stays SQL's.
    db.execute("CREATE PROPERTY GRAPH g VERTEX TABLES (person KEY (id) LABEL person PROPERTIES (name))")
    check(db.execute("USE g MATCH (n:person) RETURN n.name"), [('ann',)], 'SQL\'s CREATE PROPERTY GRAPH')
    db.execute("DROP PROPERTY GRAPH g")
    db.close()


def dump_roundtrip(work):
    src, dst = os.path.join(work, 'src'), os.path.join(work, 'dst')
    with dsadb.connect(live=src) as db:
        db.execute("CREATE GRAPH TYPE st " + SOCIAL)
        db.execute("CREATE GRAPH TYPE \"Quoted Type\" { (:\"Mixed\" {\"Odd Name\" VARCHAR(5) NOT NULL}) }")
        db.execute("CREATE GRAPH s :: st")
        db.execute("USE s INSERT (a:Person {name: 'ann', age: 30})-[:Knows {since: 2001}]->(b:Person {name: 'bob'})")

    def run(*args, data=None):
        call = subprocess.run([CLI, *args], input=data or b"", stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              timeout=120)
        assert call.returncode == 0, (args, call.stderr.decode(errors='replace'))
        return call.stdout
    first = run('--database', src, '--dump')
    check(first.count(b'CREATE GRAPH TYPE '), 2, 'the types are dumped')
    check(b'.graph_types' in first, False, 'the hidden table is not')
    run('--database', dst, data=first)
    check(run('--database', dst, '--dump'), first, 'the same dump again')
    with dsadb.connect(live=dst) as db:
        check(db.execute("USE s MATCH (a)-[e:Knows]->(b) RETURN a.name, e.since, b.name"), [('ann', 2001, 'bob')],
              'the graph restored')
        db.execute("CREATE GRAPH q :: \"Quoted Type\"")
        check(columns(db, 'q_Mixed'), [('id', 'integer', 'NO'), ('Odd Name', 'character varying', 'NO')],
              'a quoted type restored')
        db.execute("DROP GRAPH s")
        check(tables(db, 's_'), [], 'DROP GRAPH after the restore')


forms()
errors()
for seed in range(6):
    model(random.Random(seed))
sql_graph()
with tempfile.TemporaryDirectory() as work:
    dump_roundtrip(work)
print("GQL graph types: %d checks passed" % checks)
