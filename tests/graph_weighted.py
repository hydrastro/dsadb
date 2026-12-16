"""Weighted routes against exhaustive enumeration and DSADB visibility rules."""
from contextlib import closing
import importlib.util
from pathlib import Path
import random
import sqlite3
import sys
import tempfile
import unittest

from graph_components import DDL, MIN, MAX, TAG, populate
from examples.graph_weighted import Route, cheapest_path, cheapest_paths, minimum_costs


def oracle(vs, edges, start, target, *, direction="out", edge_tag=None,
           min_weight=None, max_cost=None):
    if start not in vs or target not in vs:
        return None
    best = None
    todo = [(0, (start,))]
    while todo:
        cost, path = todo.pop()
        v = path[-1]
        if v == target:
            key = cost, len(path), path[1::2], path
            if best is None or key < best:
                best = key
            continue
        for eid, a, b, tag, w in edges:
            if w is None or edge_tag is not None and tag != edge_tag:
                continue
            if min_weight is not None and w < min_weight:
                continue
            if max_cost is not None and cost + w > max_cost:
                continue
            if v == a and direction != "in":
                nxt = b
            elif v == b and direction != "out":
                nxt = a
            else:
                continue
            if nxt in vs and nxt not in path[::2]:
                todo.append((cost + w, path + (eid, nxt)))
    return None if best is None else Route(best[0], best[-1])


class Interface(unittest.TestCase):
    def test_one_bound_read(self):
        calls = []

        class Spy:
            def execute(self, sql, params):
                calls.append((sql, params))
                return iter([(1, -3, 0, MAX, 2), (0, 0, None, None, None),
                             (0, MAX, 0, 0, None)])

        spy = Spy()
        self.assertEqual(minimum_costs(spy, []), [])
        self.assertEqual(calls, [])
        pairs = [(0, MAX), (MAX, 0), (0, MAX)]
        self.assertEqual(minimum_costs(spy, iter(pairs), edge_tag=TAG, min_weight=2), [2, None, 2])
        self.assertEqual(len(calls), 1)
        sql, params = calls[0]
        self.assertEqual(params, [TAG, 2])
        self.assertNotIn(TAG, sql)
        self.assertNotIn(";", sql)
        for args in ({"direction": "bad"}, {"max_cost": True}, {"max_cost": -1}, {"max_cost": 2.5}):
            with self.assertRaises(ValueError):
                cheapest_paths(spy, pairs, **args)
        for pair in [(True, 1), (MIN-1, 0), (1,), ("1", 1), (0, MAX+1)]:
            with self.assertRaises(ValueError):
                cheapest_paths(spy, [pair])
        self.assertEqual(len(calls), 1)

    def test_deep_zero_cost_path(self):
        n = 8000

        class Chain:
            def execute(self, sql, params):
                for i in range(n):
                    yield 1, i, i, i+1, 0
                    yield 0, i, None, None, None
                yield 0, n, None, None, None
                yield 1, -1, n, 0, 0

        self.assertEqual(cheapest_path(Chain(), 0, n).ids[::2], tuple(range(n+1)))
        self.assertEqual(minimum_costs(Chain(), [(i, n) for i in range(n)]), [0] * n)


class Portable:
    def setUp(self):
        self.db = self.connect()
        self.addCleanup(self.db.close)
        for statement in DDL:
            self.db.execute(statement)

    def check_batch(self, vs, es, pairs, **opts):
        want = [oracle(vs, es, a, b, **opts) for a, b in pairs]
        self.assertEqual(cheapest_paths(self.db, iter(pairs), **opts), want)
        self.assertEqual(minimum_costs(self.db, pairs, **opts),
                         [None if r is None else r.cost for r in want])

    def test_random(self):
        rng = random.Random(9711)
        for trial in range(40):
            vs = [MIN, -4, 0, 2, MAX]
            rng.shuffle(vs)
            endpoints = vs + [99]
            es = [(eid, rng.choice(endpoints), rng.choice(endpoints), rng.choice(["x", None, TAG]),
                   rng.choice([None, 0, 1, 2, MAX])) for eid in rng.sample(range(-24, 25), 13)]
            self.db.execute("BEGIN")
            populate(self.db, vs, es)
            for direction in ("out", "in", "either"):
                for options in ({}, {"max_cost": 2}, {"edge_tag": TAG}, {"min_weight": 1}):
                    with self.subTest(trial=trial, direction=direction, options=options):
                        pairs = [(a, b) for a in endpoints for b in endpoints]
                        self.check_batch(vs, es, pairs, direction=direction, **options)
                        common = [(a, vs[0]) for a in vs] + [(vs[1], vs[0]), (99, 99)]
                        self.check_batch(vs, es, common, direction=direction, **options)
            self.db.execute("ROLLBACK")

    def test_zero_and_ties(self):
        db = self.db
        vs = [0, 1, 2, 3, 4]
        es = [(10, 0, 2, "x", 1), (11, 0, 1, "x", 0), (-1, 1, 3, "x", 3),
              (15, 2, 3, "x", 2), (14, 2, 3, "x", 2), (-5, 0, 0, "x", 0),
              (-4, 1, 0, "x", 0), (-3, 1, 4, "x", 0), (-2, 4, 3, "x", 3),
              (0, 0, 3, "x", None)]
        populate(db, vs, es)
        tie = Route(3, (0, 10, 2, 14, 3))
        self.assertEqual(cheapest_path(db, 0, 3), tie)
        self.assertEqual(cheapest_paths(db, [(0, 3), (2, 3), (0, 3)])[0], tie)
        self.assertEqual(cheapest_path(db, 3, 0, direction="in"), Route(3, (3, -1, 1, 11, 0)))
        self.assertEqual(cheapest_path(db, 0, 4, max_cost=0), Route(0, (0, 11, 1, -3, 4)))
        self.assertIsNone(cheapest_path(db, 0, 3, max_cost=2))
        db.execute("BEGIN")
        db.execute("INSERT INTO graph_edge VALUES(99,0,3,'x',3)")
        self.assertEqual(cheapest_path(db, 0, 3), Route(3, (0, 99, 3)))
        db.execute("ROLLBACK")
        self.assertEqual(cheapest_path(db, 0, 3), tie)

    def test_negative_missing_and_large(self):
        db = self.db
        populate(db, [1, 2, 3], [(1, 1, 2, "x", MAX), (2, 2, 3, "x", MAX),
                                  (3, 1, 99, "x", -1), (4, 99, 3, "x", -1)])
        self.assertEqual(cheapest_path(db, 1, 3).cost, 2 * MAX)
        db.execute("INSERT INTO graph_edge VALUES(5,1,3,'y',-10)")
        for fn in (cheapest_paths, minimum_costs):
            with self.assertRaises(ValueError):
                fn(db, [(1, 1)])
        self.assertEqual(cheapest_path(db, 1, 3, edge_tag="x").cost, 2 * MAX)
        self.assertEqual(cheapest_path(db, 1, 3, min_weight=0).cost, 2 * MAX)


class SQLite(Portable, unittest.TestCase):
    def connect(self):
        return sqlite3.connect(":memory:", isolation_level=None)

    def test_bad_weight(self):
        populate(self.db, [1, 2], [(1, 1, 2, None, 0.5)])
        with self.assertRaises(ValueError):
            cheapest_path(self.db, 1, 2)


class DSADB(Portable, unittest.TestCase):
    def connect(self):
        return dsadb.connect()

    def test_role_changes(self):
        db = self.db
        populate(db, [1, 2, 3], [(1, 1, 2, None, -1), (2, 2, 3, None, 0),
                                  (3, 1, 3, None, 0), (4, 1, 3, None, 8)])
        for sql in ("CREATE ROLE ann", "GRANT SELECT ON graph_vertex TO ann",
                    "GRANT SELECT ON graph_edge TO ann", "ALTER TABLE graph_vertex ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE graph_edge ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY vs ON graph_vertex USING (id<>2)",
                    "CREATE POLICY es ON graph_edge USING (id<>3)"):
            db.execute(sql)
        with self.assertRaises(ValueError):
            cheapest_path(db, 1, 3)
        db.execute("SET SESSION AUTHORIZATION ann")
        self.assertEqual(cheapest_path(db, 1, 3), Route(8, (1, 4, 3)))
        self.assertEqual(minimum_costs(db, [(1, 3), (2, 2)]), [8, None])
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        db.execute("REVOKE SELECT ON graph_edge FROM ann")
        db.execute("SET SESSION AUTHORIZATION ann")
        with self.assertRaises(dsadb.Error) as ex:
            cheapest_path(db, 1, 3)
        self.assertEqual(ex.exception.sqlstate, "42501")

    def test_pinned_cost(self):
        with tempfile.TemporaryDirectory() as work:
            folder = str(Path(work) / "graph")
            with closing(dsadb.connect(live=folder)) as db:
                for sql in DDL:
                    db.execute(sql)
                populate(db, [0, 1, 2], [(0, 0, 1, None, 1), (1, 1, 2, None, 2),
                                         (2, 0, 2, None, 9)])
                db.vacuum_indexed()
            with dsadb.connect(live=folder, paged_write=True, write_memory=32) as writer:
                with dsadb.connect(live=folder, reader=True) as old:
                    writer.execute("UPDATE graph_edge SET weight=0 WHERE id=2")
                    with dsadb.connect(live=folder, reader=True) as fresh:
                        self.assertEqual(cheapest_path(old, 0, 2), Route(3, (0, 0, 1, 1, 2)))
                        self.assertEqual(cheapest_path(fresh, 0, 2), Route(0, (0, 2, 2)))
                        self.assertEqual(cheapest_path(writer, 0, 2), cheapest_path(fresh, 0, 2))


if __name__ == "__main__":
    if len(sys.argv) > 1:
        spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
        dsadb = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(dsadb)
    else:
        DSADB = unittest.skip("pass the DSADB Python extension path")(DSADB)
    unittest.main(argv=[sys.argv[0]], verbosity=2)
