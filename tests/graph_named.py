"""Named graph query API: independent exhaustive oracle and invoking-role checks."""
import itertools
from pathlib import Path
import random
import tempfile

import dsadb


def quote(name):
    return '"' + name.replace('"', '""') + '"'


def definition(db, name="g", vertex="vertices", edge="edges", vid="id",
               eid="id", src="src", dst="dst"):
    g, v, e, vi, ei, a, b = map(quote, (name, vertex, edge, vid, eid, src, dst))
    db.execute(f'CREATE PROPERTY GRAPH {g} '
               f'VERTEX TABLES ("public".{v} KEY ({vi})) '
               f'EDGE TABLES ("public".{e} KEY ({ei}) '
               f'SOURCE KEY ({a}) REFERENCES "public".{v} ({vi}) '
               f'DESTINATION KEY ({b}) REFERENCES "public".{v} ({vi}))')


def populate(db, vertices, edges):
    db.execute("CREATE TABLE vertices(id INTEGER PRIMARY KEY)")
    db.execute("CREATE TABLE edges(id INTEGER PRIMARY KEY,src INTEGER,dst INTEGER)")
    db.executemany("INSERT INTO vertices VALUES (?)", [(i,) for i in vertices])
    db.executemany("INSERT INTO edges VALUES (?,?,?)", edges)
    definition(db)


def oracle(vertices, edges, start, target, direction, depth):
    if start not in vertices or target not in vertices:
        return None
    paths = []

    def walk(path):
        at = path[-1]
        if at == target:
            paths.append(path)
            return
        if depth is not None and (len(path) - 1) // 2 == depth:
            return
        for eid, src, dst in edges:
            if direction in ("out", "either") and at == src:
                other = dst
            elif direction in ("in", "either") and at == dst:
                other = src
            else:
                continue
            if other in vertices and other not in path[::2]:
                walk(path + (eid, other))

    walk((start,))
    return min(paths, key=lambda p: (len(p), p), default=None)


def error(call, state):
    try:
        call()
    except dsadb.Error as e:
        assert e.sqlstate == state, (state, e)
    else:
        raise AssertionError(f"expected SQLSTATE {state}")


def differential():
    rng = random.Random(51)
    cases = 0
    vertices = [-2147483648, -14, 0, 3, 2147483647]
    probes = vertices + [50]
    for _ in range(8):
        edges = [(eid, rng.choice(vertices), rng.choice(probes))
                 for eid in rng.sample(range(-50, 50), 17)]
        with dsadb.connect() as db:
            populate(db, vertices, edges)
            for start, target, way, depth in itertools.product(probes, probes,
                                                               ("out", "in", "either"), (0, 2, None)):
                want = oracle(vertices, edges, start, target, way, depth)
                got = db.graph_named_shortest_path("g", start, target, direction=way, max_hops=depth)
                assert got == want, (start, target, way, depth, got, want, edges)
                cases += 1
    return cases


def policies_and_binding():
    with dsadb.connect() as db:
        populate(db, [1,2,3,4], [(1,1,2),(2,2,4),(3,1,3),(4,3,4),(5,1,4)])
        path = db.graph_named_shortest_path
        assert path("g",1,4) == (1,5,4)
        db.execute("CREATE SCHEMA shadow")
        db.execute("CREATE TABLE shadow.vertices(id INTEGER PRIMARY KEY)")
        db.execute("CREATE TABLE shadow.edges(id INTEGER PRIMARY KEY,src INTEGER,dst INTEGER)")
        db.execute("INSERT INTO shadow.vertices VALUES (1),(4)")
        db.execute("INSERT INTO shadow.edges VALUES (777,1,4)")
        db.execute("SET SCHEMA shadow")
        assert path("g",1,4) == (1,5,4)
        db.execute("SET SCHEMA public")
        db.execute("BEGIN")
        db.execute("SAVEPOINT tmp")
        db.execute("DELETE FROM edges WHERE id=5")
        assert path("g",1,4) == (1,1,2,2,4)
        db.execute("ROLLBACK TO tmp")
        assert path("g",1,4) == (1,5,4)
        db.execute("ROLLBACK")
        for sql in ("CREATE ROLE reader", "GRANT SELECT ON vertices TO reader",
                    "GRANT SELECT ON edges TO reader", "ALTER TABLE vertices ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE edges ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY visible_vertices ON vertices USING (id<>2)",
                    "CREATE POLICY visible_edges ON edges USING (id<>5)"):
            db.execute(sql)
        db.execute("SET SESSION AUTHORIZATION reader")
        assert path("g",1,4) == (1,3,3,4,4)
        assert path("g",2,2,max_hops=0) is None
        assert path("g",1,1,max_hops=0) == (1,)
        assert path("g",4,1,direction="in") == (4,4,3,3,1)
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        assert path("g",1,4) == (1,5,4)
        db.execute("REVOKE SELECT ON edges FROM reader")
        db.execute("GRANT SELECT ON shadow.edges TO reader")
        db.execute("SET SESSION AUTHORIZATION reader")
        error(lambda: path("g",1,4), "42501")
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        db.execute("GRANT SELECT ON edges TO reader")
        db.execute("REVOKE SELECT ON vertices FROM reader")
        db.execute("SET SESSION AUTHORIZATION reader")
        error(lambda: path("g",1,4), "42501")
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        db.execute("DROP PROPERTY GRAPH g")
        error(lambda: path("g",1,4), "42704")
        db.execute("CREATE TABLE edited(id INTEGER PRIMARY KEY,src INTEGER,dst INTEGER)")
        db.execute("INSERT INTO edited VALUES (66,1,4)")
        definition(db, edge="edited")
        assert path("g",1,4) == (1,66,4)
        db.execute("SET SESSION AUTHORIZATION reader")
        error(lambda: path("g",1,4), "42501")


def identifiers():
    name = 'MiXed "graph"; SELECT'
    vertex = 'V' + '"' * 62
    edge = 'Edge"; SELECT * FROM private_rows; --'
    vid, eid, src, dst = ('"key"', 'Id"', 'FROM', 'WHERE')
    v, e, vi, ei, a, b = map(quote, (vertex, edge, vid, eid, src, dst))
    with dsadb.connect() as db:
        db.execute("CREATE TABLE private_rows(id INTEGER)")
        db.execute("INSERT INTO private_rows VALUES (123)")
        db.execute(f"CREATE TABLE {v} ({vi} INTEGER PRIMARY KEY)")
        db.execute(f"CREATE TABLE {e} ({ei} INTEGER PRIMARY KEY, {a} INTEGER, {b} INTEGER)")
        db.execute(f"INSERT INTO {v} VALUES (1),(4)")
        db.execute(f"INSERT INTO {e} VALUES (-3,1,4)")
        definition(db, name=name, vertex=vertex, edge=edge, vid=vid, eid=eid, src=src, dst=dst)
        path = db.graph_named_shortest_path
        assert path(name,1,4) == (1,-3,4)
        error(lambda: path(name.lower(),1,4), "42704")
        error(lambda: path('missing"; DROP TABLE private_rows; --',1,4), "42704")
        try:
            path(name + "\0ignored",1,4)
        except ValueError:
            pass
        else:
            raise AssertionError("an embedded NUL must not select a valid graph prefix")
        assert db.execute("SELECT id FROM private_rows") == [(123,)]
        assert path(name,1,4) == (1,-3,4)
        db.execute("SET sql_mode = ''")
        assert path(name,1,4) == (1,-3,4)
        db.execute("SET sql_mode = DEFAULT")


def reopened():
    with tempfile.TemporaryDirectory() as work:
        live, snapshot = (str(Path(work) / name) for name in ("live", "graph.snap"))
        with dsadb.connect(live=live) as db:
            populate(db, [1,2,3], [(23,1,2),(24,2,3)])
            db.save(snapshot)
        for kwargs in ({"live":live}, {"load":snapshot}, {"snapshot":snapshot}):
            with dsadb.connect(**kwargs) as db:
                assert db.graph_named_shortest_path("g",1,3) == (1,23,2,24,3), kwargs
                assert db.graph_named_shortest_path("g",1,3,max_hops=1) is None
                db.integrity_check()


if __name__ == "__main__":
    cases = differential()
    policies_and_binding()
    identifiers()
    reopened()
    print(f"named graph: {cases} independent paths, role, binding and reopen checks passed")
