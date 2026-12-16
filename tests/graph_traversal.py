"""Native DSA BFS against an independent exhaustive simple-path search."""
import importlib.util
import itertools
from pathlib import Path
import random
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "examples"))
from graph_paths import DDL, distances, paths, shortest_path, shortest_paths

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)


def oracle(vertices, edges, start, target, direction, limit, tag, minimum):
    if start not in vertices or target not in vertices:
        return None
    best = None

    def visit(path):
        nonlocal best
        if path[-1] == target:
            if best is None or (len(path), path) < (len(best), best):
                best = path
            return
        if limit is not None and len(path) // 2 == limit or best and len(path) >= len(best):
            return
        for eid, a, b, label, weight in edges:
            if tag is not None and tag != label or minimum is not None and (weight is None or weight < minimum):
                continue
            if direction != "in" and path[-1] == a:
                dest = b
            elif direction != "out" and path[-1] == b:
                dest = a
            else:
                continue
            if dest in vertices and dest not in path[::2]:
                visit(path + (eid, dest))

    visit((start,))
    return best


def populate(db, vertices, edges):
    for sql in DDL:
        db.execute(sql)
    db.executemany("INSERT INTO graph_vertex VALUES(?,NULL)", [(v,) for v in vertices])
    db.executemany("INSERT INTO graph_edge VALUES(?,?,?,?,?)", edges)


def comparisons():
    rng = random.Random(48715)
    count = batched = hops = 0
    for _ in range(10):
        vertices = [-2147483648, -9, 0, 7, 42, 2147483647]
        ids = rng.sample(range(-100, 100), 17)
        edges = [(eid, rng.choice(vertices), rng.choice(vertices + [99]), rng.choice([None, "x", "y"]),
                  rng.choice([None, -1, 0, 3])) for eid in ids]
        with dsadb.connect() as db:
            populate(db, vertices, edges)
            for start, target, direction in itertools.product(vertices, vertices, ("out", "in", "either")):
                for limit, tag, weight in [(None, None, None), (2, "x", None), (3, None, 0)]:
                    want = oracle(vertices, edges, start, target, direction, limit, tag, weight)
                    got = shortest_path(db, start, target, direction=direction, max_hops=limit,
                                        edge_tag=tag, min_weight=weight)
                    assert got == want, (start, target, direction, limit, tag, weight, want, got, edges)
                    count += 1
            pairs = list(itertools.product(vertices, vertices)) + [(99, 99), (-9, 99), (0, 0), (42, -9)]
            rng.shuffle(pairs)
            for direction in ("out", "in", "either"):
                for limit, tag, weight in [(None, None, None), (2, "x", None), (3, None, 0), (0, None, None)]:
                    want = [oracle(vertices, edges, start, target, direction, limit, tag, weight)
                            for start, target in pairs]
                    got = shortest_paths(db, iter(pairs), direction=direction, max_hops=limit,
                                         edge_tag=tag, min_weight=weight)
                    assert got == want, (pairs, direction, limit, tag, weight, want, got, edges)
                    batched += len(got)
                    for group in (pairs, [(v, 7) for v in vertices], [(7, v) for v in vertices],
                                  [(v, t) for t in (0, 7) for v in vertices]):
                        routes = [oracle(vertices, edges, start, target, direction, limit, tag, weight)
                                  for start, target in group]
                        expected = [None if path is None else len(path) // 2 for path in routes]
                        actual = distances(db, iter(group), direction=direction, max_hops=limit,
                                           edge_tag=tag, min_weight=weight)
                        assert actual == expected, (group, direction, limit, expected, actual)
                        hops += len(actual)
    print(f"Native BFS passed {count} single and {batched} batched shortest-path comparisons")
    print(f"Native BFS passed {hops} distance comparisons")


def expect_error(db, sql, status, **kwargs):
    try:
        db.graph_shortest_path(sql, 1, 2, **kwargs)
    except dsadb.Error as e:
        assert e.status == status, (sql, e)
        return
    raise AssertionError(sql)


def permissions():
    with dsadb.connect() as db:
        populate(db, [1, 2, 3, 4], [(10, 1, 2, "x", 1), (-5, 1, 2, "x", 1), (12, 2, 4, "x", 9),
                                     (14, 1, 4, "y", 1), (15, 2, 2, None, None), (16, 1, 99, None, None)])
        assert shortest_path(db, 1, 2) == (1, -5, 2)
        pairs = [(1, 4), (2, 2), (1, 2), (1, 4), (3, 3)]
        owner = [(1, 14, 4), (2,), (1, -5, 2), (1, 14, 4), (3,)]
        assert shortest_paths(db, pairs) == owner
        assert shortest_paths(db, []) == []
        assert distances(db, []) == []
        assert distances(db, pairs) == [1, 0, 1, 1, 0]
        assert distances(db, [(1, 4), (2, 4)], edge_tag="x") == [2, 1]
        assert distances(db, [(1, 4), (2, 4)], edge_tag="x", max_hops=1) == [None, 1]
        for invalid, problem in (([(1,)], ValueError), ([(1, 2, 3)], ValueError), ([(1, None)], TypeError)):
            try:
                shortest_paths(db, invalid)
            except problem:
                pass
            else:
                raise AssertionError(invalid)
        try:
            shortest_paths(db, [(1, 4), (1, 2**31)])
        except dsadb.Error as e:
            assert e.status == "RANGE"
        else:
            raise AssertionError("overflowed graph endpoint")
        assert shortest_paths(db, pairs) == owner
        assert shortest_path(db, 1, 4) == (1, 14, 4)
        assert shortest_path(db, 1, 4, edge_tag="x") == (1, -5, 2, 12, 4)
        assert shortest_path(db, 1, 4, edge_tag="x' OR 1=1 --") is None
        assert shortest_path(db, 1, 99) is None
        assert shortest_path(db, 1, 2, max_hops=0) is None
        assert shortest_path(db, 3, 3, max_hops=0) == (3,)
        assert shortest_path(db, 99, 99) is None
        expect_error(db, "SELECT 0,1,1", "STATE")
        expect_error(db, "DELETE FROM graph_edge RETURNING 1,id,src,dst", "STATE")
        expect_error(db, "SELECT 0,1,1,'bad'", "TYPE")
        expect_error(db, "SELECT 4,1,1,1", "TYPE")
        expect_error(db, "SELECT 1,1,CAST(NULL AS INT),1", "TYPE")
        expect_error(db, "SELECT 0,1,0,0 UNION ALL SELECT 0,1,0,0", "CONSTRAINT")
        expect_error(db, "SELECT 1,7,1,2 UNION ALL SELECT 1,7,2,1", "CONSTRAINT")
        for sql in ("CREATE ROLE ann", "GRANT SELECT ON graph_vertex TO ann",
                    "GRANT SELECT ON graph_edge TO ann", "ALTER TABLE graph_vertex ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE graph_edge ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY vs ON graph_vertex USING (id<>2)",
                    "CREATE POLICY es ON graph_edge USING (id<>14)"):
            db.execute(sql)
        # Reuse the same query across changes of principal.
        assert shortest_path(db, 1, 4) == (1, 14, 4)
        db.execute("SET SESSION AUTHORIZATION ann")
        assert shortest_path(db, 1, 4) is None
        assert shortest_path(db, 2, 2) is None
        assert shortest_paths(db, pairs) == [None, None, None, None, (3,)]
        assert distances(db, pairs) == [None, None, None, None, 0]
        assert paths(db, 1, 0, 3) == [(1,)]
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        assert shortest_path(db, 1, 4) == (1, 14, 4)
        assert shortest_paths(db, pairs) == owner
        db.execute("REVOKE SELECT ON graph_edge FROM ann")
        db.execute("SET SESSION AUTHORIZATION ann")
        try:
            shortest_path(db, 1, 4)
        except dsadb.Error as e:
            assert e.sqlstate == "42501", e
        else:
            raise AssertionError("missing edge-table permission was ignored")
        try:
            shortest_paths(db, pairs)
        except dsadb.Error as e:
            assert e.sqlstate == "42501", e
        else:
            raise AssertionError("batch ignored edge-table privilege")
        try:
            distances(db, pairs)
        except dsadb.Error as e:
            assert e.sqlstate == "42501", e
        else:
            raise AssertionError("distance ignored edge-table privilege")


def live(work):
    folder = str(Path(work) / "graph")
    n = 1200
    with dsadb.connect(live=folder) as db:
        db.execute("BEGIN")
        populate(db, range(n + 1), [(i + 1, i, i + 1, None, None) for i in reversed(range(n))])
        db.execute("CREATE INDEX fg ON graph_edge(src)")
        db.execute("CREATE INDEX bg ON graph_edge(dst)")
        db.execute("COMMIT")
        db.execute("SET paged_secondary=on")
        db.vacuum_indexed()
    long_path = (0,) + tuple(x for i in range(1, n + 1) for x in (i, i))
    with dsadb.connect(live=folder, paged_write=True, write_memory=32) as db:
        db.execute("SET paged_secondary=on")
        with dsadb.connect(live=folder, reader=True) as old:
            assert shortest_path(old, 0, n) == long_path
            assert shortest_path(db, 0, n, max_hops=n - 1) is None
            assert shortest_path(db, n, 0, direction="in") == long_path[::-1]
            db.execute("BEGIN")
            db.execute("DELETE FROM graph_vertex WHERE id=400")
            assert shortest_path(db, 0, n) is None
            db.execute("ROLLBACK")
            assert shortest_path(db, 0, n) == long_path
            db.execute("INSERT INTO graph_edge VALUES(0,0,?,NULL,1)", (n,))
            assert shortest_path(db, 0, n) == (0, 0, n)
            pairs = [(0, n), (n, 0), (0, n - 1), (0, n)]
            assert shortest_paths(db, pairs) == [(0, 0, n), None, long_path[:-2], (0, 0, n)]
            assert shortest_paths(old, pairs) == [long_path, None, long_path[:-2], long_path]
            assert distances(db, pairs) == [1, None, n - 1, 1]
            assert distances(old, pairs) == [n, None, n - 1, n]
            to_last = [(i, n) for i in range(n + 1)]
            assert distances(old, to_last) == list(range(n, -1, -1))
            assert distances(db, to_last) == [1] + list(range(n - 1, -1, -1))
            assert shortest_path(old, 0, n) == long_path
    with dsadb.connect(live=folder, reader=True) as fresh:
        assert shortest_path(fresh, n, 0, direction="either") == (n, 0, 0)


comparisons()
permissions()
with tempfile.TemporaryDirectory() as work:
    live(work)
print("Graph permissions, RLS, pinned readers, rollback and 1200-hop path passed")
