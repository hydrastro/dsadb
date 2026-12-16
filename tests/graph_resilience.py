"""Brute-force removal oracle and end-to-end read-only audit tests."""
from contextlib import closing
import importlib.util
import json
import os
from pathlib import Path
import random
import sqlite3
import subprocess
import sys
import tempfile
import unittest

from graph_components import DDL, MIN, MAX, TAG, populate
from examples.graph_audit import graph_audit
from examples.graph_dependencies import dependency_plan, strongly_connected_components
from examples.graph_weighted import cheapest_path, cheapest_paths, minimum_costs
from examples.graph_resilience import Bridge, Resilience, VertexCut, resilience, resilience_rows


def oracle(vertices, edges):
    """Repeatedly merge sets after each possible single failure."""
    vertices = set(vertices)
    edges = [(e, a, b) for e, a, b in edges if a in vertices and b in vertices]

    def groups(nodes, omitted=()):
        result = [{v} for v in nodes]
        for eid, a, b in edges:
            if a not in nodes or b not in nodes or eid in omitted:
                continue
            left = next(group for group in result if a in group)
            right = next(group for group in result if b in group)
            if left != right:
                result.remove(right)
                left.update(right)
        return result

    def labels(parts):
        return tuple(sorted((v, min(g)) for g in parts for v in g))

    def impact(group, omitted=()):
        parts = groups(group, omitted)
        sizes = tuple(sorted(map(len, parts)))
        separated = sum(len(a)*len(b) for i, a in enumerate(parts) for b in parts[:i])
        return sizes, separated

    cuts, bridges = [], []
    original = groups(vertices)
    for group in original:
        for v in group:
            sizes, separated = impact(group - {v})
            if len(sizes) > 1:
                cuts.append(VertexCut(v, sizes, separated))
        for eid, a, b in edges:
            if a in group:
                sizes, separated = impact(group, (eid,))
                if len(sizes) > 1:
                    bridges.append(Bridge(eid, sizes, separated))
    blocks = groups(vertices, {b.edge for b in bridges})
    return Resilience(labels(original), labels(blocks), tuple(sorted(cuts)),
                      tuple(sorted(bridges)), len(edges))


def project(vs, es):
    return [(0, v, None, None) for v in vs] + [(1, *edge) for edge in es]


class Oracle(unittest.TestCase):
    def test_removal_model(self):
        rng = random.Random(1994)
        for i in range(240):
            vs = [MIN, 0, MAX, -4, 2, 9, 3, 5, 6][:rng.randrange(10)]
            ends = vs + [99]
            es = [(eid, rng.choice(ends), rng.choice(ends))
                  for eid in rng.sample(range(-24, 25), rng.randrange(20))]
            rows = project(vs, es)
            want = oracle(vs, es)
            for _ in range(2):
                rng.shuffle(rows)
                self.assertEqual(resilience_rows(iter(rows)), want)

    def test_large_star_and_chain(self):
        n = 10001
        star = resilience_rows(project(range(n), [(i, i, 0) for i in range(1, n)]))
        self.assertEqual(star.vertex_cuts, (VertexCut(0, (1,) * (n-1), (n-1)*(n-2)//2),))
        chain = resilience_rows(project(range(n), [(i, i-1, i) for i in range(1, n)]))
        self.assertEqual(len(chain.bridges), n-1)
        self.assertEqual(chain.vertex_cuts[4999], VertexCut(5000, (5000, 5000), 25000000))

    def test_bound_and_single_read(self):
        calls = []

        class Spy:
            def execute(self, sql, params):
                calls.append((sql, params))
                return iter(project([0, 1], [(2, 0, 1)]))

        report = graph_audit(Spy(), edge_tag=TAG, min_weight=2, max_rows=3)
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0][1], [TAG, 2, 4])
        self.assertNotIn(TAG, calls[0][0])
        self.assertEqual(report["bridges"][0]["edge"], 2)
        for invalid in [True, -1, 0, MAX, 2.5]:
            with self.assertRaises(ValueError):
                graph_audit(Spy(), max_rows=invalid)
        self.assertEqual(len(calls), 1)


class Portable:
    def setUp(self):
        self.db = self.connect()
        self.addCleanup(self.db.close)
        for sql in DDL:
            self.db.execute(sql)

    def test_limit_is_global(self):
        populate(self.db, [1, 2, 3], [(1, 1, 2, TAG, 1), (2, 2, 3, TAG, 2), (3, 1, 3, "other", 0)])
        for fn, args in [(cheapest_path, (1, 3)), (cheapest_paths, ([(1, 3)],)),
                         (minimum_costs, ([(1, 3)],)), (dependency_plan, ()),
                         (strongly_connected_components, ()), (resilience, ())]:
            with self.subTest(fn=fn.__name__):
                self.assertEqual(fn(self.db, *args, edge_tag=TAG, max_rows=5),
                                 fn(self.db, *args, edge_tag=TAG))
                for limit in (2, 3, 4):
                    with self.assertRaisesRegex(ValueError, "exceeds max_rows"):
                        fn(self.db, *args, edge_tag=TAG, max_rows=limit)

    def test_audit_limit(self):
        self.assertTrue(graph_audit(self.db)["acyclic"])
        vs = [-1, 0, 1, 2, 3, 4]
        es = [(1, -1, 0, TAG, 1), (2, 0, 1, TAG, 1), (3, 1, 0, "x", None),
              (4, 1, 2, TAG, 2), (5, 2, 2, TAG, 2), (6, 2, 3, TAG, 2),
              (7, 3, 99, TAG, 3), (8, 99, 4, TAG, 2)]
        populate(self.db, vs, es)
        for count in (1, 6, 7, 13):
            with self.assertRaisesRegex(ValueError, "exceeds max_rows"):
                graph_audit(self.db, max_rows=count)
        result = graph_audit(self.db, details=True, max_rows=14)
        self.assertEqual(result["weak_components"], 2)
        self.assertEqual(result["strong_components"], 5)
        self.assertEqual(result["edges"], 6)
        self.assertEqual(result["cyclic_vertices"], 3)
        self.assertEqual(result["blocked"], (3,))
        self.assertEqual(result["runnable"], 2)
        self.assertEqual(result["cycles"], ((0, 2, 1, 3, 0), (2, 5, 2)))
        self.assertEqual([b["edge"] for b in result["bridges"]], [4, 1, 6])
        self.assertEqual([v["vertex"] for v in result["vertex_cuts"]], [1, 0, 2])
        self.assertNotIn("99", json.dumps(result))
        self.assertEqual(resilience(self.db), oracle(vs, [e[:3] for e in es]))
        filtered = graph_audit(self.db, edge_tag=TAG, min_weight=1, max_rows=13)
        self.assertEqual(len(filtered["bridges"]), 4)
        self.assertEqual(filtered["cyclic_vertices"], 1)
        self.assertNotIn("arcs", filtered)
        self.db.execute("BEGIN")
        self.db.execute("DELETE FROM graph_edge WHERE id=5")
        self.assertTrue(graph_audit(self.db, edge_tag=TAG)["acyclic"])
        self.db.execute("ROLLBACK")
        self.assertEqual(graph_audit(self.db, details=True), result)


class SQLite(Portable, unittest.TestCase):
    def connect(self):
        return sqlite3.connect(":memory:", isolation_level=None)


class DSADB(Portable, unittest.TestCase):
    def connect(self):
        return dsadb.connect()

    def test_policy_and_revoke(self):
        db = self.db
        populate(db, [1, 2, 3, 4], [(1, 1, 2, None, 1), (2, 2, 3, None, 1),
                                     (3, 3, 1, None, 1), (4, 1, 3, None, 1), (5, 3, 4, None, 1)])
        for sql in ("CREATE ROLE ann", "GRANT SELECT ON graph_vertex TO ann",
                    "GRANT SELECT ON graph_edge TO ann", "ALTER TABLE graph_vertex ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE graph_edge ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY vs ON graph_vertex USING (id<>2)",
                    "CREATE POLICY es ON graph_edge USING (id<>4)"):
            db.execute(sql)
        self.assertFalse(graph_audit(db)["acyclic"])
        db.execute("SET SESSION AUTHORIZATION ann")
        report = graph_audit(db, details=True)
        self.assertTrue(report["acyclic"])
        self.assertEqual(report["weak_labels"], ((1, 1), (3, 1), (4, 1)))
        self.assertEqual(report["edges"], 2)
        self.assertEqual([b["edge"] for b in report["bridges"]], [3, 5])
        self.assertEqual(resilience(db).vertex_cuts, (VertexCut(3, (1, 1), 1),))
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        db.execute("REVOKE SELECT ON graph_vertex FROM ann")
        db.execute("SET SESSION AUTHORIZATION ann")
        with self.assertRaises(dsadb.Error) as ex:
            graph_audit(db)
        self.assertEqual(ex.exception.sqlstate, "42501")

    def test_snapshot_cli(self):
        populate(self.db, [1, 2], [(1, 1, 2, "x", 1), (2, 2, 1, "x", 0)])
        script = Path(__file__).resolve().parents[1] / "examples/graph_audit.py"
        with tempfile.TemporaryDirectory() as work:
            snapshot = Path(work) / "input.dsix"
            self.db.save_indexed(snapshot)
            before = snapshot.read_bytes()

            def run(*args):
                return subprocess.run([sys.executable, "-B", str(script), "--snapshot", str(snapshot),
                                       "--require-dag", *args], env=dict(os.environ,
                                       PYTHONPATH=str(Path(dsadb.__file__).parent)),
                                      text=True, capture_output=True, check=False)

            result = run("--details")
            self.assertEqual(result.returncode, 3, result.stderr)
            self.assertEqual(json.loads(result.stdout)["cycles"], [[1, 1, 2, 2, 1]])
            result = run("--min-weight", "1")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(json.loads(result.stdout)["acyclic"])
            result = run("--max-rows", "3")
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertFalse(result.stdout)
            self.assertIn("exceeds max_rows", result.stderr)
            self.assertEqual(snapshot.read_bytes(), before)


if __name__ == "__main__":
    if len(sys.argv) > 1:
        spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
        dsadb = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(dsadb)
    else:
        DSADB = unittest.skip("pass the DSADB Python extension path")(DSADB)
    unittest.main(argv=[sys.argv[0]], verbosity=2)
