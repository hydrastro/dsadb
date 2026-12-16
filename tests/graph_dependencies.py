"""Directed graph tests. Pass a DSADB extension path to also run native SQL tests."""
from contextlib import closing
import importlib.util
from pathlib import Path
import random
import sqlite3
import sys
import tempfile
import unittest

from graph_components import DDL, MIN, MAX, TAG, FILTERS, populate
from examples.graph_dependencies import (DependencyPlan, dependency_plan, plan_rows,
                                         strong_labels, strongly_connected_components)


def model(vertices, edges, tag=None, minimum=None):
    """Transitive closure, simple cycle enumeration and destructive source removal."""
    vs = sorted(vertices)
    graph = [(i, u, v) for i, u, v, t, w in edges if u in vs and v in vs
             and (tag is None or t == tag) and (minimum is None or w is not None and w >= minimum)]
    reach = {(a, b) for _, a, b in graph}
    for k in vs:
        reach |= {(a, b) for a in vs for b in vs if (a, k) in reach and (k, b) in reach}
    label = {v: min([v] + [u for u in vs if (u, v) in reach and (v, u) in reach]) for v in vs}
    arcs = sorted({(label[a], label[b]) for _, a, b in graph if label[a] != label[b]})
    cyclic = {v for v in vs if (v, v) in reach}

    def best_cycle(root):
        candidates = []
        todo = [(root,)]
        while todo:
            path = todo.pop()
            for e, a, b in graph:
                if a != path[-1] or label[b] != root:
                    continue
                if b == root:
                    candidates.append(path + (e, b))
                elif b not in path[::2]:
                    todo.append(path + (e, b))
        return min(candidates, key=lambda p: (len(p), p[1::2]))

    def peel(nodes, pairs):
        left = set(nodes)
        result = []
        while left:
            layer = left - {b for a, b in pairs if a in left}
            if not layer:
                break
            result.append(tuple(sorted(layer)))
            left -= layer
        return tuple(result), tuple(sorted(left - cyclic))

    runnable, blocked = peel(vs, [(a, b) for _, a, b in graph])
    layers, _ = peel(label.values(), arcs)
    cycles = tuple(best_cycle(v) for v in vs if v in cyclic and label[v] == v)
    return DependencyPlan(tuple(label.items()), tuple(arcs), layers, cycles, blocked, runnable)


def project(vs, es):
    return [(0, v, None, None) for v in vs] + [(1, i, a, b) for i, a, b, _, _ in es]


class Rows(unittest.TestCase):
    def test_bad_rows(self):
        for row in [(1, 0, MIN-1, 1), (0, True, 1, 1), (0, MAX+1, 1, 1),
                    (1, 1, None, 2), (True, 1, 1, 1), (1, 1, 1), (3, 0, 0, 0)]:
            with self.assertRaises(ValueError):
                plan_rows([row])
        for kind in (0, 1):
            with self.assertRaises(ValueError):
                strong_labels([(kind, 1, 1, 1), (kind, 1, 2, 2)])

    def test_witness_tiebreak_and_order(self):
        vs = [MIN, -9, 0, 1, 2, 3, 5, MAX]
        es = [(42, MIN, -9), (0, -9, MIN), (1, MIN, 0), (3, 0, MIN),
              (-2, MIN, 0), (-3, MIN, 1), (2, 1, -9), (-1, 0, MIN),
              (4, 2, 2), (5, 2, 2), (6, 2, 3), (7, 3, 5), (8, -9, 5),
              (9, 2, 3), (10, 5, 99), (11, 99, MAX)]
        es = [(*e, None, None) for e in es]
        rows = project(vs, es)
        expected = model(vs, es)
        self.assertEqual(expected.cycles, ((MIN, -2, 0, -1, MIN), (2, 4, 2)))
        self.assertEqual(expected.runnable_layers, ((MAX,),))
        self.assertEqual(expected.blocked, (3, 5))
        self.assertIsNone(expected.order)
        rng = random.Random(2027)
        for _ in range(25):
            rng.shuffle(rows)
            self.assertEqual(plan_rows(iter(rows)), expected)

    def test_long_chain_with_feedback(self):
        n = 12000
        rows = [(1, i, i, i+1) for i in range(n-1)] + [(0, i, 0, 0) for i in range(n)]
        self.assertEqual(plan_rows(rows).order, tuple(range(n)))
        plan = plan_rows(rows + [(1, -1, n-1, 0)])
        self.assertEqual(plan.component_layers, ((0,),))
        self.assertEqual(plan.cycles[0][::2], (*range(n), 0))
        self.assertEqual(plan.runnable_layers, ())

    def test_one_statement(self):
        calls = []

        class Spy:
            def execute(self, sql, params):
                calls.append((sql, params))
                return iter(())

        for fn in (dependency_plan, strongly_connected_components):
            calls.clear()
            fn(Spy(), edge_tag=TAG, min_weight=0)
            self.assertEqual(len(calls), 1)
            sql, params = calls[0]
            self.assertEqual(params, [TAG, 0])
            self.assertNotIn(TAG, sql)
            self.assertNotIn(";", sql)


class Portable:
    def setUp(self):
        self.db = self.connect()
        self.addCleanup(self.db.close)
        for statement in DDL:
            self.db.execute(statement)

    def test_filters_and_random(self):
        rng = random.Random(732)
        self.assertEqual(dependency_plan(self.db).order, ())
        for trial in range(48):
            vs = [0, MIN, MAX, 2, -3, 5, 8, 9][:rng.randrange(1, 9)]
            endpoints = vs + [99]
            es = [(i, rng.choice(endpoints), rng.choice(endpoints),
                   rng.choice(["rail", None, "bus", TAG, ""]), rng.choice([None, 0, -1, 3]))
                  for i in range(-9, rng.randrange(-8, 13))]
            rng.shuffle(es)
            rng.shuffle(vs)
            self.db.execute("BEGIN")
            populate(self.db, vs, es)
            for tag, weight in FILTERS:
                with self.subTest(trial=trial, tag=tag, minimum=weight):
                    expected = model(vs, es, tag, weight)
                    opts = {"edge_tag": tag, "min_weight": weight}
                    self.assertEqual(dependency_plan(self.db, **opts), expected)
                    self.assertEqual(strongly_connected_components(self.db, **opts), list(expected.labels))
            self.db.execute("ROLLBACK")

    def test_rollback(self):
        populate(self.db, [1, 2, 3], [(1, 1, 2, None, 1), (2, 2, 3, None, 1)])
        self.assertEqual(dependency_plan(self.db).order, (1, 2, 3))
        self.db.execute("BEGIN")
        self.db.execute("INSERT INTO graph_edge VALUES(3,3,1,NULL,NULL)")
        self.assertIsNone(dependency_plan(self.db).order)
        self.db.execute("DELETE FROM graph_vertex WHERE id=2")
        self.assertEqual(dependency_plan(self.db).order, (3, 1))
        self.db.execute("ROLLBACK")
        self.assertEqual(dependency_plan(self.db).order, (1, 2, 3))


class SQLite(Portable, unittest.TestCase):
    def connect(self):
        return sqlite3.connect(":memory:", isolation_level=None)


class DSADB(Portable, unittest.TestCase):
    def connect(self):
        return dsadb.connect()

    def test_role_visibility(self):
        db = self.db
        populate(db, [1, 2, 3], [(1, 1, 2, "x", 1), (2, 2, 3, "x", 1),
                                  (3, 3, 1, "x", 1), (4, 1, 3, "x", 1)])
        for sql in ("CREATE ROLE ann", "GRANT SELECT ON graph_vertex TO ann",
                    "GRANT SELECT ON graph_edge TO ann", "ALTER TABLE graph_vertex ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE graph_edge ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY vs ON graph_vertex USING (id<>2)",
                    "CREATE POLICY es ON graph_edge USING (id<>4)"):
            db.execute(sql)
        self.assertEqual(dependency_plan(db).cycles, ((1, 4, 3, 3, 1),))
        db.execute("SET SESSION AUTHORIZATION ann")
        self.assertEqual(dependency_plan(db).order, (3, 1))
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        for table in ("graph_edge", "graph_vertex"):
            db.execute(f"REVOKE SELECT ON {table} FROM ann")
            db.execute("SET SESSION AUTHORIZATION ann")
            for fn in (dependency_plan, strongly_connected_components):
                with self.assertRaises(dsadb.Error) as ex:
                    fn(db)
                self.assertEqual(ex.exception.sqlstate, "42501")
            db.execute("SET SESSION AUTHORIZATION DEFAULT")
            db.execute(f"GRANT SELECT ON {table} TO ann")

    def test_old_reader(self):
        with tempfile.TemporaryDirectory() as work:
            folder = str(Path(work) / "graph")
            with closing(dsadb.connect(live=folder)) as db:
                for sql in DDL:
                    db.execute(sql)
                populate(db, range(3), [(1, 0, 1, None, 0), (2, 1, 2, None, 0)])
                db.vacuum_indexed()
            with dsadb.connect(live=folder, paged_write=True, write_memory=32) as writer:
                with dsadb.connect(live=folder, reader=True) as old:
                    writer.execute("INSERT INTO graph_edge VALUES(3,1,0,NULL,1)")
                    self.assertEqual(dependency_plan(old).order, (0, 1, 2))
                    with dsadb.connect(live=folder, reader=True) as fresh:
                        self.assertEqual(dependency_plan(fresh).blocked, (2,))
                        self.assertEqual(dependency_plan(fresh).cycles, ((0, 1, 1, 3, 0),))
                        self.assertEqual(dependency_plan(writer), dependency_plan(fresh))


if __name__ == "__main__":
    if len(sys.argv) > 1:
        spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
        dsadb = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(dsadb)
    else:
        DSADB = unittest.skip("pass the DSADB Python extension path")(DSADB)
    unittest.main(argv=[sys.argv[0]], verbosity=2)
