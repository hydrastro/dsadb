"""Minimum-cost assignments against independent exhaustive simple paths."""
from contextlib import closing
from itertools import chain, count
import json
from pathlib import Path
import random
import sqlite3
import subprocess
import sys
import tempfile
import unittest

from graph_components import DDL, MIN, MAX, TAG, populate
from graph_weighted import oracle
from examples.graph_coverage import graph_coverage
from examples.graph_weighted import Nearest, Route, minimum_costs, nearest_sources, nearest_paths

try:
    import dsadb
except ImportError:
    dsadb = None


def exhaustive(vertices, edges, sources, targets, **options):
    rows, routes = [], []
    for target in targets:
        candidates = []
        for source in set(sources):
            route = oracle(vertices, edges, source, target, **options)
            if route is not None:
                candidates.append((route.cost, len(route.ids)//2, source, route.ids[1::2], route))
        if candidates:
            cost, hops, source, _, path = min(candidates)
            rows.append(Nearest(target, source, cost, hops))
            routes.append(path)
        else:
            rows.append(None)
            routes.append(None)
    return rows, routes


class Common:
    def setUp(self):
        self.db = self.connect()
        self.addCleanup(self.db.close)
        for sql in DDL:
            self.db.execute(sql)

    def test_coverage(self):
        populate(self.db, [-1, 0, 3, 5], [(3, -1, 3, TAG, MAX), (5, 0, 5, TAG, 0)])
        report = graph_coverage(self.db, [-1, -1, 0, 42], iter([3, 42, 3, 5, 3]), details=True)
        self.assertEqual((report["requested"], report["assigned"]), (5, 4))
        self.assertEqual(report["unassigned_targets"], [42])
        self.assertEqual(report["by_source"], [
            dict(source=-1, assigned=3, total_cost=3*MAX, highest_cost=MAX),
            dict(source=0, assigned=1, total_cost=0, highest_cost=0)])
        self.assertEqual(report["assignments"][0], dict(vertex=3, source=-1, cost=MAX, hops=1))
        self.assertIsNone(report["assignments"][1])
        report = graph_coverage(self.db, [-1, 0], [3, 5, 3], max_cost=0)
        self.assertEqual(report["unassigned_targets"], [3, 3])
        self.assertNotIn("assignments", report)
        with self.assertRaises(ValueError):
            graph_coverage(self.db, [0], [5], max_rows=None)

    def test_ties_and_duplicates(self):
        # The higher source reaches 5 first. An equal-cost arrival via the
        # lower source must replace it and propagate that choice across 5.
        vs = [-7, 0, 3, 4, 5, 6, 8, 30]
        es = [(9, 0, 3, TAG, 0), (1, 3, 5, TAG, 5), (11, -7, 4, TAG, 5),
              (-1, -7, 4, TAG, 5), (3, 4, 5, TAG, 0), (4, 5, 6, TAG, 0),
              (7, 6, 5, TAG, 0), (6, 0, 8, None, 5), (8, 4, 8, TAG, 0),
              (12, -7, 0, TAG, 0), (14, 6, 30, None, None), (15, 5, 123, TAG, -1)]
        populate(self.db, vs, es)
        targets = [5, 6, 8, 0, 6, 30, 123]
        expected = [Nearest(5, -7, 5, 2), Nearest(6, -7, 5, 3), Nearest(8, 0, 5, 1),
                    Nearest(0, 0, 0, 0), Nearest(6, -7, 5, 3), None, None]
        for sources in ([0, -7], [-7, 0, -7, 123]):
            self.assertEqual(nearest_sources(self.db, iter(sources), iter(targets)), expected)
            self.assertEqual(nearest_paths(self.db, sources, [6, 0, 30]),
                             [Route(5, (-7, -1, 4, 3, 5, 4, 6)), Route(0, (0,)), None])
            self.assertEqual(nearest_sources(self.db, sources, [8], edge_tag=TAG), [Nearest(8, -7, 5, 2)])
        self.assertEqual(nearest_sources(self.db, [123]), [])
        self.assertEqual(nearest_sources(self.db, [30]), [Nearest(30, 30, 0, 0)])

    def test_random_oracle(self):
        rng = random.Random(14791)
        vs = [MIN, -9, 0, 2, 4, MAX]
        ends = vs + [99]
        for trial in range(32):
            rng.shuffle(vs)
            edges = [(eid, rng.choice(ends), rng.choice(ends), rng.choice([None, TAG]),
                      rng.choice([None, 0, 0, 1, 2, MAX])) for eid in rng.sample(range(-24, 25), 16)]
            sources = rng.sample(ends, 3) + [99]
            targets = ends + ends[1:4]
            self.db.execute("BEGIN")
            populate(self.db, vs, edges)
            for direction in ("out", "in", "either"):
                for filters in ({}, {"edge_tag": TAG}, {"min_weight": 1}, {"max_cost": 0}):
                    opts = dict(direction=direction, **filters)
                    rows, paths = exhaustive(vs, edges, sources, targets, **opts)
                    with self.subTest(trial=trial, options=opts):
                        self.assertEqual(nearest_paths(self.db, sources, targets, **opts), paths)
                        self.assertEqual(nearest_sources(self.db, sources, targets, **opts), rows)
                        self.assertEqual(nearest_sources(self.db, reversed(sources), **opts),
                                         sorted(set(rows) - {None}))
            self.db.execute("ROLLBACK")

    def test_limits_and_empty(self):
        db = self.db
        populate(db, [0, 1, 2, 3], [(i, i, i+1, TAG, MAX) for i in range(3)])
        self.assertEqual(nearest_sources(db, [0], [3], max_cost=3*MAX, max_rows=7),
                         [Nearest(3, 0, 3*MAX, 3)])
        self.assertEqual(nearest_paths(db, [0], [3], max_cost=3*MAX-1), [None])
        self.assertEqual(nearest_sources(db, [], [1, 99]), [None, None])
        self.assertEqual(nearest_paths(db, [0], []), [])
        self.assertEqual(nearest_sources(db, []), [])
        for fn in (nearest_sources, nearest_paths):
            for bad in ([True], [None], [MIN-1], [1.5], [MAX+1]):
                with self.assertRaises(ValueError):
                    fn(db, bad, [1])
                with self.assertRaises(ValueError):
                    fn(db, [0], bad)
            for name, value in (("max_sources", 1), ("max_targets", 1), ("max_rows", 6),
                                ("max_cost", -1), ("direction", "bad"), ("max_sources", False)):
                with self.assertRaises(ValueError):
                    fn(db, [0, 0], [1, 1], **{name: value})
        with self.assertRaises(ValueError):
            nearest_paths(db, [0], [3, 0, 3], max_output_ids=14)
        rows = nearest_paths(db, [0], [3, 0, 3], max_output_ids=15)
        self.assertEqual([r.cost for r in rows], [3*MAX, 0, 3*MAX])
        with self.assertRaises(ValueError):
            nearest_sources(db, [0], max_targets=3)
        self.assertEqual(nearest_sources(db, [0], max_targets=1, max_cost=0), [Nearest(0, 0, 0, 0)])
        self.assertEqual(nearest_paths(db, [77], [3], max_output_ids=0), [None])

    def test_zero_and_negative(self):
        db = self.db
        self.assertEqual(nearest_sources(db, [1]), [])
        self.assertEqual(nearest_sources(db, [1], [2]), [None])
        populate(db, [1, 2, 3], [(1, 1, 2, TAG, 0), (2, 3, 3, None, -1)])
        for sources in ([1], [97]):
            with self.assertRaises(ValueError):
                nearest_sources(db, sources, [99])
        self.assertEqual(nearest_sources(db, [1], min_weight=0), [Nearest(1, 1, 0, 0), Nearest(2, 1, 0, 1)])
        db.execute("BEGIN")
        db.execute("DELETE FROM graph_vertex WHERE id=3")
        self.assertEqual(nearest_paths(db, [1], [2]), [Route(0, (1, 1, 2))])
        db.execute("ROLLBACK")
        with self.assertRaises(ValueError):
            nearest_paths(db, [1], [2])


class SQLite(Common, unittest.TestCase):
    def connect(self):
        return sqlite3.connect(":memory:", isolation_level=None)


class Portable(unittest.TestCase):
    def test_coverage_iterator_limits(self):
        stream = count()
        with self.assertRaisesRegex(ValueError, "max_targets"):
            graph_coverage(None, [1], stream, max_targets=3)
        self.assertEqual(next(stream), 4)

    def test_read_count_and_iterator_limits(self):
        class Spy:
            calls = 0

            def execute(self, sql, params):
                self.calls += 1
                return [(0, 1, 0, 0, None), (0, 2, 0, 0, None), (1, 4, 1, 2, 5)]

        db = Spy()
        self.assertEqual(nearest_sources(db, [], [1]), [None])
        self.assertEqual(nearest_paths(db, [2], []), [])
        for name in ("sources", "targets"):
            stream = iter(range(8))
            with self.assertRaises(ValueError):
                nearest_sources(db, stream if name == "sources" else [1],
                                stream if name == "targets" else [2], **{"max_"+name: 2})
            self.assertEqual(next(stream), 3)
        self.assertEqual(db.calls, 0)
        self.assertEqual(nearest_sources(db, chain([1], [99]), [2, 2]), [Nearest(2, 1, 5, 1)]*2)
        self.assertEqual(db.calls, 1)


@unittest.skipUnless(dsadb, "requires the dsadb module")
class Native(Common, unittest.TestCase):
    def connect(self):
        db = dsadb.connect()
        self.assertTrue(hasattr(db, "graph_nearest_sources"))
        return db

    def test_coverage_cli(self):
        script = Path(__file__).resolve().parents[1] / "examples" / "graph_coverage.py"

        def run(*options, code=0, data=""):
            p = subprocess.run([sys.executable, "-B", str(script), *options], text=True,
                               input=data, capture_output=True)
            self.assertEqual(p.returncode, code, p.stderr)
            if code == 1:
                self.assertEqual(p.stdout, "")
                self.assertIn("graph coverage failed", p.stderr)
                return None
            return json.loads(p.stdout)

        self.assertEqual(run("--demo", "--direction", "in")["by_source"][0]["source"], 10)
        populate(self.db, [10, 20, 30, 40], [(1, 10, 30, TAG, 7), (2, 20, 30, TAG, 3)])
        with tempfile.TemporaryDirectory() as work:
            snapshot = Path(work) / "depots.dsix"
            self.db.save_indexed(snapshot)
            original = snapshot.read_bytes()
            options = ("--snapshot", str(snapshot), "--source", "10", "--source", "20",
                       "--backend", "native", "--require-all")
            targets = Path(work) / "targets.txt"
            targets.write_text("30\n\n40\n30\n")
            result = run(*options, "--target-file", str(targets), "--details", code=3)
            self.assertEqual(result["unassigned_targets"], [40])
            self.assertEqual(result["by_source"][0]["total_cost"], 6)
            self.assertEqual(result["assignments"][0], result["assignments"][2])
            self.assertEqual(run(*options, "--target", "30")["assigned"], 1)
            for data in ("30\n?", "\n", "3"*65, "30\n40\n30"):
                run(*options, "--target-file", "-", "--max-targets", "2", code=1, data=data)
            self.assertEqual(snapshot.read_bytes(), original)

    def test_direct_iterators_and_invalid_projection(self):
        db = self.db
        sql = "SELECT 0,1,1,1,1"
        self.assertEqual(db.graph_nearest_sources(sql, [1]), [(1, 1, 0, 0)])
        self.assertEqual(db.graph_nearest_paths(sql, [1], [1, 2]), [(0, (1,)), None])
        self.assertEqual(db.graph_nearest_sources("not SQL", [], [1]), [None])
        self.assertEqual(db.graph_nearest_paths("not SQL", [1], []), [])
        for arg in ("sources", "targets"):
            stream = count()
            opts = {"sources": [1], "targets": [1], arg: stream, "max_"+arg: 3}
            with self.assertRaisesRegex(ValueError, "max_"+arg):
                db.graph_nearest_sources(sql, **opts)
            self.assertEqual(next(stream), 4)
        for value in (True, 1.0, MAX+1, 10**120):
            with self.assertRaises(ValueError):
                db.graph_nearest_sources(sql, [value])
        with self.assertRaises(ValueError):
            db.graph_nearest_paths(sql, [1], None)
        with self.assertRaises(dsadb.Error):
            db.graph_nearest_sources("SELECT 0,1,1,1", [1])
        with self.assertRaises(dsadb.Error):
            db.graph_nearest_paths("DELETE FROM graph_vertex RETURNING 0,id,1,1,1", [1], [1])
        self.assertEqual(db.graph_nearest_sources(sql, [1], max_cost=10**100), [(1, 1, 0, 0)])

    def test_iteration_can_close_connection(self):
        db = self.db

        def targets():
            db.close()
            yield 1

        with self.assertRaises(dsadb.Error) as ex:
            db.graph_nearest_sources("SELECT 0,1,1,1,1", [1], targets())
        self.assertEqual(ex.exception.sqlstate, "08003")

    def test_scattered_batches_with_small_budget(self):
        from bench.graph_api import fixture
        n = 4096
        ids = [(i*100000007) % 2147483647 - 1073741824 for i in range(n)]
        with tempfile.TemporaryDirectory() as work:
            snapshot = Path(work) / "sparse.dsix"
            fixture(snapshot, ids, 64 << 20)
            # Five copies of every target. The original implementation
            # overlapped the input edges with the entire result array.
            pairs = [(ids[0], v) for v in ids] * 5
            with dsadb.connect(snapshot=str(snapshot), memory_limit=2 << 20) as db:
                self.assertEqual(minimum_costs(db, pairs, backend="native"), list(range(n))*5)
            with dsadb.connect(snapshot=str(snapshot), memory_limit=1280 << 10) as db:
                expected = [Nearest(v, ids[i-i%64], i%64, i%64//16 + i%16) for i, v in enumerate(ids)]
                self.assertEqual(nearest_sources(db, ids[::64], ids*5, backend="native"), expected*5)
                with self.assertRaises(dsadb.Error) as ex:
                    minimum_costs(db, pairs * 3, backend="native")
                self.assertEqual(ex.exception.status, "LIMIT")
                self.assertEqual(nearest_sources(db, ids[::64], [ids[1]]), expected[1:2])

    def test_policies(self):
        db = self.db
        populate(db, [1, 2, 3, 4], [(1, 1, 2, None, 0), (2, 2, 3, None, 0),
                                    (3, 1, 3, None, 1), (4, 4, 3, None, 2)])
        for sql in ("CREATE ROLE ann", "GRANT SELECT ON graph_vertex TO ann",
                    "GRANT SELECT ON graph_edge TO ann", "ALTER TABLE graph_vertex ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE graph_edge ENABLE ROW LEVEL SECURITY", "CREATE POLICY vs ON graph_vertex USING (id<>2)",
                    "CREATE POLICY es ON graph_edge USING (id<>3)"):
            db.execute(sql)
        sources = [1, 2, 4]
        self.assertEqual(nearest_sources(db, sources, [3]), [Nearest(3, 2, 0, 1)])
        db.execute("SET SESSION AUTHORIZATION ann")
        self.assertEqual(nearest_sources(db, sources, [2, 3]), [None, Nearest(3, 4, 2, 1)])
        self.assertEqual(nearest_paths(db, sources, [3]), [Route(2, (4, 4, 3))])
        report = graph_coverage(db, sources, [2, 3, 999], details=True)
        self.assertEqual(report["unassigned_targets"], [2, 999])
        self.assertEqual([r["source"] for r in report["by_source"]], [4])
        self.assertEqual(report["assignments"][::2], [None, None])
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        db.execute("REVOKE SELECT ON graph_edge FROM ann")
        db.execute("SET SESSION AUTHORIZATION ann")
        for fn in (nearest_sources, nearest_paths):
            with self.assertRaises(dsadb.Error) as ex:
                fn(db, sources, [3])
            self.assertEqual(ex.exception.sqlstate, "42501")

    def test_pinned(self):
        with tempfile.TemporaryDirectory() as work:
            folder = str(Path(work) / "graph")
            with closing(dsadb.connect(live=folder)) as db:
                for sql in DDL:
                    db.execute(sql)
                populate(db, [1, 2, 3], [(1, 2, 3, TAG, 4)])
                db.vacuum_indexed()
            with dsadb.connect(live=folder, paged_write=True, write_memory=32) as db:
                with dsadb.connect(live=folder, reader=True) as old:
                    db.execute("INSERT INTO graph_edge VALUES(2,1,3,NULL,1)")
                    self.assertEqual(nearest_sources(db, [1, 2], [3]), [Nearest(3, 1, 1, 1)])
                    self.assertEqual(nearest_sources(old, [1, 2], [3]), [Nearest(3, 2, 4, 1)])


if __name__ == "__main__":
    unittest.main(verbosity=2)
