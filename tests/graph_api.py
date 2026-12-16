"""Run with make test-graph."""
import itertools
from pathlib import Path
import random
import sqlite3
import tempfile
import unittest

import dsadb
from graph_components import DDL, MIN, MAX, TAG, populate
from examples.graph_queries import component_count, component_sizes, components, connected
from examples.graph_paths import _projection
from examples.graph_weighted import Route, cheapest_path, cheapest_paths, costs_from, minimum_costs


class NativeComponents(unittest.TestCase):
    def setUp(self):
        self.db = dsadb.connect()
        self.addCleanup(self.db.close)
        for sql in DDL:
            self.db.execute(sql)

    def test_examples(self):
        db = self.db
        self.assertEqual(components(db, backend="native"), [])
        self.assertEqual(component_sizes(db), [])
        self.assertEqual(component_count(db), 0)
        self.assertEqual(connected(db, [(9, 9)]), [None])
        populate(db, [0, -2, 1, 7], [(1, 0, -2, TAG, 1), (2, -2, 0, TAG, 3),
                                     (3, 0, 7, "x", None), (4, 1, 88, "x", 4)])
        self.assertEqual(components(db), [(-2, -2), (0, -2), (1, 1), (7, -2)])
        self.assertEqual(component_sizes(db), [(-2, 3), (1, 1)])
        self.assertEqual(component_count(db, mode="strong"), 3)
        self.assertEqual(component_sizes(db, edge_tag=TAG), [(-2, 2), (1, 1), (7, 1)])
        pairs = [(1, 0), (0, 7), (0, -2), (88, 88), (0, 0), (0, 7)]
        self.assertEqual(connected(db, iter(pairs)), [False, True, True, None, True, True])
        self.assertEqual(connected(db, pairs, mode="strong"), [False, False, True, None, True, False])

    def test_random_partitions(self):
        db = self.db
        rng = random.Random(14714)
        vertices = [MIN, -9, 0, 2, 4, 5, MAX]
        ends = vertices + [3]
        pairs = list(itertools.product(ends, repeat=2))
        for _ in range(32):
            rng.shuffle(vertices)
            edges = [(i, rng.choice(ends), rng.choice(ends), rng.choice([None, TAG]),
                      rng.choice([-1, 1, 2, None])) for i in rng.sample(range(-40, 40), 19)]
            db.execute("BEGIN")
            populate(db, vertices, edges)
            for mode in ("weak", "strong"):
                for filters in ({}, {"edge_tag": TAG}, {"min_weight": 0}):
                    for fn, args in ((components, ()), (component_sizes, ()), (component_count, ()),
                                     (connected, (pairs,))):
                        opts = dict(mode=mode, **filters)
                        self.assertEqual(fn(db, *args, backend="native", **opts),
                                         fn(db, *args, backend="python", **opts))
            db.execute("ROLLBACK")

    def test_max_rows(self):
        db = self.db
        populate(db, [1, 2], [(1, 1, 2, TAG, 1), (2, 1, 99, "x", None)])
        for backend in ("native", "python"):
            for n in (False, 0, -1, 1.5, 2**31-1, 3):
                with self.assertRaises(ValueError):
                    component_count(db, max_rows=n, backend=backend)
            self.assertEqual(component_count(db, max_rows=4, backend=backend), 1)
            self.assertEqual(component_count(db, edge_tag=TAG, max_rows=3, backend=backend), 1)
        sql, params = _projection(None, None)
        with self.assertRaises(ValueError):
            db.graph_component_count(sql, params=params, max_rows=3)
        self.assertEqual(db.graph_component_count(sql, max_rows=4), 1)

    def test_portable(self):
        db = sqlite3.connect(":memory:")
        self.addCleanup(db.close)
        for sql in DDL:
            db.execute(sql)
        populate(db, [1, 2, 3], [(2, 1, 2, "x", 0)])
        self.assertEqual(connected(db, [(1, 2), (2, 3), (1, 4)]), [True, False, None])
        self.assertEqual(component_count(db, mode="strong"), 3)
        with self.assertRaises(RuntimeError):
            components(db, backend="native")
        with self.assertRaises(ValueError):
            components(db, backend="ignored")

    def test_validation(self):
        db = self.db
        self.assertEqual(db.graph_connected("not SQL", []), [])
        for bad in ([(1,)], [(1, True)], [(0, 2**31)], [(-2**32, 0)], [("0", 1)]):
            with self.assertRaises(ValueError):
                db.graph_connected("SELECT 0,1,1,1", bad)
        for bad in ("SELECT 0,1,2", "SELECT 0,1,1,'bad'", "SELECT 3,1,2,3",
                    "SELECT 1,1,0,1 UNION ALL SELECT 1,1,0,1",
                    "INSERT INTO graph_vertex VALUES(4,'x') RETURNING 0,id,1,1"):
            with self.assertRaises(dsadb.Error):
                db.graph_components(bad)
        self.assertEqual(components(db), [])
        with self.assertRaises(ValueError):
            db.graph_components("SELECT 0,1,1,1", mode="undirected")
        with self.assertRaises(dsadb.Error) as ex:
            db.graph_components("SELECT 0,1,1,1 WHERE 1=?")
        self.assertEqual(ex.exception.sqlstate, "07001")

    def test_iteration_can_close_connection(self):
        db = self.db

        def pairs():
            db.close()
            yield 1, 2

        with self.assertRaises(dsadb.Error) as ex:
            db.graph_connected("SELECT 0,1,1,1", pairs())
        self.assertEqual(ex.exception.sqlstate, "08003")

    def test_retry_after_rollback(self):
        db = self.db
        populate(db, [1, 2], [(1, 1, 2, TAG, 2)])
        self.assertEqual(connected(db, [(1, 2)]), [True])
        db.execute("BEGIN")
        db.execute("DELETE FROM graph_vertex WHERE id=2")
        self.assertEqual(connected(db, [(1, 2)]), [None])
        db.execute("ROLLBACK")
        self.assertEqual(connected(db, [(1, 2)]), [True])

    def test_roles(self):
        db = self.db
        populate(db, [1, 2, 3], [(1, 1, 2, None, 1), (2, 2, 3, None, 1), (3, 1, 3, None, 3)])
        for sql in ("CREATE ROLE ann", "GRANT SELECT ON graph_vertex TO ann",
                    "GRANT SELECT ON graph_edge TO ann", "ALTER TABLE graph_vertex ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE graph_edge ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY vs ON graph_vertex USING (id<>2)",
                    "CREATE POLICY es ON graph_edge USING (id<>3)"):
            db.execute(sql)
        pairs = [(1, 3), (2, 2), (1, 1)]
        self.assertEqual(connected(db, pairs), [True, True, True])
        db.execute("SET SESSION AUTHORIZATION ann")
        self.assertEqual(connected(db, pairs), [False, None, True])
        self.assertEqual(component_sizes(db), [(1, 1), (3, 1)])
        self.assertEqual(costs_from(db, 1), [(1, 0)])
        self.assertEqual(costs_from(db, 2), [])
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        self.assertEqual(component_count(db), 1)
        db.execute("REVOKE SELECT ON graph_edge FROM ann")
        db.execute("SET SESSION AUTHORIZATION ann")
        for fn, args in ((components, ()), (component_sizes, ()), (component_count, ()), (connected, (pairs,)),
                         (costs_from, (1,))):
            with self.assertRaises(dsadb.Error) as ex:
                fn(db, *args)
            self.assertEqual(ex.exception.sqlstate, "42501")

    def test_pinned(self):
        with tempfile.TemporaryDirectory() as work:
            folder = str(Path(work) / "graph")
            with dsadb.connect(live=folder) as write:
                for s in DDL:
                    write.execute(s)
                populate(write, [1, 2], [])
                write.vacuum_indexed()
            with dsadb.connect(live=folder, paged_write=True, write_memory=32) as write:
                with dsadb.connect(live=folder, reader=True) as old:
                    self.assertEqual(component_count(old), 2)
                    write.execute("INSERT INTO graph_edge VALUES(1,1,2,NULL,2)")
                    self.assertEqual(component_count(write), 1)
                    self.assertEqual(costs_from(write, 1), [(1, 0), (2, 2)])
                    self.assertEqual(costs_from(old, 1), [(1, 0)])
                    self.assertEqual(component_count(old), 2)
                    with dsadb.connect(live=folder, reader=True) as fresh:
                        self.assertEqual(component_count(fresh), 1)

    def test_interleaved(self):
        sql = "SELECT 1,8,7,9 UNION ALL SELECT 0,9,0,0 UNION ALL SELECT 0,7,0,0"
        self.assertEqual(self.db.graph_components(sql), [(7, 7), (9, 7)])
        self.assertEqual(self.db.graph_component_count(sql, mode="strong"), 2)


class NativeRoutes(unittest.TestCase):
    def setUp(self):
        self.db = dsadb.connect()
        self.addCleanup(self.db.close)
        for sql in DDL:
            self.db.execute(sql)

    def test_costs_from(self):
        db = self.db
        self.assertEqual(costs_from(db, 0, backend="native"), [])
        populate(db, [MIN, 0, 3, 5, 6, 8, MAX],
                 [(1, 0, 3, TAG, 0), (2, 3, MIN, TAG, 2), (3, MIN, 0, TAG, 3),
                  (4, MIN, 5, "x", MAX), (5, 5, MAX, TAG, MAX), (6, MAX, 8, TAG, MAX),
                  (7, 0, 6, "x", None), (8, 0, 77, "x", -1)])
        for backend in ("native", "python"):
            self.assertEqual(costs_from(db, 0, max_cost=0, backend=backend), [(0, 0), (3, 0)])
            self.assertEqual(costs_from(db, 6, backend=backend), [(6, 0)])
            self.assertEqual(costs_from(db, 77, backend=backend), [])
            self.assertEqual(costs_from(db, 0, edge_tag=TAG, backend=backend), [(MIN, 2), (0, 0), (3, 0)])
            self.assertEqual(costs_from(db, 0, max_rows=15, backend=backend),
                             [(MIN, 2), (0, 0), (3, 0), (5, 2+MAX), (8, 2+3*MAX), (MAX, 2+2*MAX)])
            self.assertEqual(costs_from(db, 0, direction="in", backend=backend), [(MIN, 3), (0, 0), (3, 5)])
            with self.assertRaises(ValueError):
                costs_from(db, 0, max_rows=14, backend=backend)
            with self.assertRaises(ValueError):
                costs_from(db, True, backend=backend)
        for value in (True, 1.5, 2**31, MIN-1):
            with self.assertRaises(ValueError):
                db.graph_costs_from("SELECT 0,1,1,1,1", value)
        db.execute("INSERT INTO graph_edge VALUES(9,8,6,NULL,-1)")
        with self.assertRaises(ValueError):
            costs_from(db, 77)

    def test_costs_from_random(self):
        db = self.db
        rng = random.Random(26114)
        vertices = [MIN, -9, 0, 2, 4, 5, MAX]
        for _ in range(14):
            edges = [(i, rng.choice(vertices), rng.choice(vertices), TAG,
                      rng.choice([None, 0, 1, 3, MAX])) for i in rng.sample(range(-24, 24), 22)]
            db.execute("BEGIN")
            populate(db, vertices, edges)
            for direction in ("out", "in", "either"):
                for cap in (0, 2, None):
                    opts = dict(direction=direction, max_cost=cap)
                    start = rng.choice(vertices)
                    costs = minimum_costs(db, [(start, v) for v in vertices], backend="python", **opts)
                    expected = [(v, cost) for v, cost in zip(vertices, costs) if cost is not None]
                    for backend in ("native", "python"):
                        self.assertEqual(costs_from(db, start, backend=backend, **opts), expected)
            db.execute("ROLLBACK")

    def test_request_limit_before_sql(self):
        for fn in (connected, minimum_costs, cheapest_paths):
            for backend in ("native", "python"):
                seen = []

                def requests():
                    for i in range(10):
                        seen.append(i)
                        yield i, i

                with self.assertRaisesRegex(ValueError, "max_pairs"):
                    fn(self.db, requests(), max_pairs=2, backend=backend)
                self.assertEqual(seen, [0, 1, 2])
                self.assertEqual(fn(self.db, [], max_pairs=0, backend=backend), [])
                self.assertEqual(fn(self.db, [(1, 1)], max_pairs=1, backend=backend), [None])
                for cap in (True, -3, 0.1):
                    with self.assertRaises(ValueError):
                        fn(self.db, [], max_pairs=cap, backend=backend)

    def test_reentrant_binding(self):
        db = self.db

        class Reentrant(int):
            def __str__(self):
                db.close()
                return "42"

        with self.assertRaises(dsadb.Error) as ex:
            db.graph_component_count("SELECT 0,1,1,1 WHERE 1=?", params=[Reentrant(2**62)])
        self.assertEqual(ex.exception.sqlstate, "55000")
        self.assertEqual(db.graph_component_count("SELECT 0,1,1,1 WHERE 1=?", params=[1]), 1)

    def test_exact_costs_and_limits(self):
        db = self.db
        populate(db, range(6), [(i, i, i+1, TAG, MAX) for i in range(5)])
        want = Route(5*MAX, (0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5))
        pairs = [(0, 5), (1, 5), (0, 5), (5, 5), (3, 2), (7, 5)]
        for backend in ("native", "python"):
            for ceiling in (5*MAX, 2**64, 10**120):
                self.assertEqual(cheapest_path(db, 0, 5, max_cost=ceiling, backend=backend), want)
            self.assertIsNone(cheapest_path(db, 0, 5, max_cost=5*MAX-1, backend=backend))
            self.assertEqual(minimum_costs(db, pairs, backend=backend, max_cost=4*MAX),
                             [None, 4*MAX, None, 0, None, None])
            for bad in (True, 1.0, -1, 31):
                with self.assertRaises(ValueError):
                    cheapest_paths(db, pairs, max_output_ids=bad, backend=backend)
            rows = cheapest_paths(db, pairs, max_output_ids=32, max_rows=11, backend=backend)
            self.assertEqual(rows, [want, Route(4*MAX, want.ids[2:]), want, Route(0, (5,)), None, None])
            with self.assertRaises(ValueError):
                minimum_costs(db, pairs, max_rows=10, backend=backend)
            self.assertEqual(cheapest_paths(db, [(5, 0)], max_output_ids=0, backend=backend), [None])
            with self.assertRaises(ValueError):
                cheapest_paths(db, [(5, 5), (5, 5)], max_output_ids=1, backend=backend)

    def test_low_level(self):
        db = self.db
        sql = ("SELECT 1,4,0,9,2 UNION ALL SELECT 0,0,0,0,0 UNION ALL SELECT 0,9,0,0,0")
        self.assertEqual(db.graph_weighted_paths(sql, [(0, 9)]), [(2, (0, 4, 9))])
        self.assertEqual(db.graph_weighted_costs(sql, [(9, 0), (0, 9)]), [None, 2])
        self.assertEqual(db.graph_weighted_paths("not SQL", []), [])
        for bad in (-1, -2**100, False, "3", 1.5):
            with self.assertRaises(ValueError):
                db.graph_weighted_costs(sql, [(0, 9)], max_cost=bad)
        for invalid in ("SELECT 0,1,1,1", "SELECT 0,1,1,1,'bad'", "SELECT 2,1,1,2,3",
                        "SELECT 1,1,CAST(NULL AS INT),0,1", "SELECT 1,1,0,9,0 UNION ALL SELECT 1,1,0,9,2",
                        "DELETE FROM graph_vertex RETURNING 0,id,0,0,0"):
            with self.assertRaises(dsadb.Error):
                db.graph_weighted_paths(invalid, [(0, 9)])
        self.assertEqual(db.graph_weighted_costs(sql, [(0, 9)]), [2])

    def test_parallel_ties_and_disconnected_negative(self):
        db = self.db
        edges = [(9, 0, 1, TAG, 0), (-3, 0, 1, TAG, 0), (2, 1, 4, TAG, 2),
                 (-4, 0, 2, TAG, 0), (11, 2, 4, TAG, 2), (7, 2, 0, TAG, 0),
                 (3, 4, 0, TAG, None), (6, 8, 8, TAG, -1)]
        populate(db, [0, 1, 2, 4, 8], edges)
        for backend in ("native", "python"):
            with self.assertRaises(ValueError):
                minimum_costs(db, [(99, 99)], backend=backend)
            with self.assertRaises(ValueError):
                cheapest_path(db, 0, 4, backend=backend)
            self.assertEqual(cheapest_path(db, 0, 4, min_weight=0, backend=backend),
                             Route(2, (0, -4, 2, 11, 4)))
        db.execute("DELETE FROM graph_vertex WHERE id=8")
        for pairs in ([(0, 4)], [(0, 4), (2, 4)], [(0, 4), (0, 1)]):
            self.assertEqual(cheapest_paths(db, pairs, backend="native")[0], Route(2, (0, -4, 2, 11, 4)))
        self.assertEqual(cheapest_path(db, 4, 0, direction="in"), Route(2, (4, 2, 1, -3, 0)))

    def test_deep_sparse_routes(self):
        db = self.db
        n = 8000
        db.execute("BEGIN")
        populate(db, [i*17 for i in range(n+1)], [(i, i*17, (i+1)*17, TAG, 0)
                                                  for i in reversed(range(n))])
        db.execute("COMMIT")
        route = cheapest_path(db, 0, n*17, max_cost=0, backend="native")
        self.assertEqual(route.cost, 0)
        self.assertEqual(route.ids[::2], tuple(range(0, n*17+1, 17)))
        self.assertEqual(route.ids[1::2], tuple(range(n)))
        self.assertEqual(minimum_costs(db, ((i*17, n*17) for i in range(n))), [0]*n)
        self.assertEqual(component_sizes(db), [(0, n+1)])
        self.assertEqual(component_count(db, mode="strong"), n+1)

    def test_scattered_ids_and_shuffled_edges(self):
        db = self.db
        rng = random.Random(10237)
        vertices = rng.sample(range(MIN, MAX), 300)
        es = [(eid, rng.choice(vertices), rng.choice(vertices), TAG, rng.choice([None, 0, 1, MAX]))
              for eid in rng.sample(range(MIN, MAX), 1250)]
        populate(db, vertices, es)
        for direction in ("out", "in", "either"):
            for pairs in ([(a, b) for a in vertices[:9] for b in vertices[-7:]],
                          [(b, a) for a in vertices[:9] for b in vertices[-7:]]):
                for fn in (cheapest_paths, minimum_costs):
                    self.assertEqual(fn(db, pairs, direction=direction, backend="native"),
                                     fn(db, pairs, direction=direction, backend="python"))

    def test_memory_limit_retry(self):
        sql = "SELECT 0,value,0,0,0 FROM generate_series(1,100000)"
        with dsadb.connect(memory_limit=512*1024) as db:
            with self.assertRaises(dsadb.Error) as ex:
                db.graph_weighted_costs(sql, [(1, 2)])
            self.assertEqual(ex.exception.status, "LIMIT")
            self.assertEqual(db.graph_weighted_costs("SELECT 0,1,0,0,0", [(1, 1)]), [0])

    def test_params_can_close_connection(self):
        def params():
            self.db.close()
            yield 1

        with self.assertRaises(dsadb.Error) as ex:
            self.db.graph_weighted_paths("SELECT 0,1,0,0,0 WHERE 1=?", [(1, 1)], params=params())
        self.assertEqual(ex.exception.sqlstate, "08003")


if __name__ == "__main__":
    unittest.main(verbosity=2)
