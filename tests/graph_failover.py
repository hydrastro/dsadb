"""Two distinct nearest sources checked against exhaustive simple paths."""
from itertools import count
from pathlib import Path
import json
import random
import subprocess
import sys
import sqlite3
import tempfile
import unittest

from graph_components import DDL, MIN, MAX, TAG, populate
from graph_weighted import oracle
from examples.graph_coverage import graph_coverage
from examples.graph_weighted import (Nearest, NearestPair, Route, RoutePair, cheapest_paths, nearest_sources,
                                     nearest_paths, nearest_two_sources, nearest_two_paths)

try:
    import dsadb
except ImportError:
    dsadb = None


def exhaustive(vertices, edges, sources, targets, **options):
    labels, paths = [], []
    for v in targets:
        choices = []
        for source in set(sources):
            route = oracle(vertices, edges, source, v, **options)
            if route is not None:
                choices.append((route.cost, len(route.ids)//2, source, route.ids[1::2], route))
        choices.sort()
        rows = [Nearest(v, s, c, h) for c, h, s, _, _ in choices[:2]]
        routes = [choice[-1] for choice in choices[:2]]
        labels.append(NearestPair(rows[0], rows[1] if len(rows) == 2 else None) if rows else None)
        paths.append(RoutePair(routes[0], routes[1] if len(routes) == 2 else None) if routes else None)
    return labels, paths


class Common:
    def setUp(self):
        self.db = self.connect()
        self.addCleanup(self.db.close)
        for sql in DDL:
            self.db.execute(sql)

    def test_exhaustive(self):
        rng = random.Random(480983)
        vs = [MIN, -9, 0, 3, 5, 6, MAX]
        ends = vs + [99]
        for trial in range(40):
            rng.shuffle(vs)
            edges = [(eid, rng.choice(ends), rng.choice(ends), rng.choice([None, TAG]),
                      rng.choice([None, 0, 0, 1, 2, MAX])) for eid in rng.sample(range(-24, 25), 19)]
            sources = rng.sample(vs, 4) + [99]
            sources += sources[1:3]
            targets = ends + ends[1:4]
            self.db.execute("BEGIN")
            populate(self.db, vs, edges)
            for direction in ("out", "in", "either"):
                for filters in ({}, {"edge_tag": TAG}, {"min_weight": 1}, {"max_cost": 0}):
                    opts = dict(direction=direction, **filters)
                    rows, paths = exhaustive(vs, edges, sources, targets, **opts)
                    with self.subTest(trial=trial, options=opts):
                        self.assertEqual(nearest_two_sources(self.db, iter(sources), targets, **opts), rows)
                        self.assertEqual(nearest_two_paths(self.db, reversed(sources), iter(targets), **opts), paths)
                        self.assertEqual(nearest_two_sources(self.db, reversed(sources), **opts),
                                         sorted(set(rows) - {None}))
                        self.assertEqual(nearest_sources(self.db, sources, targets, **opts),
                                         [r.primary if r else None for r in rows])
                        self.assertEqual(nearest_paths(self.db, sources, targets, **opts),
                                         [r.primary if r else None for r in paths])
            self.db.execute("ROLLBACK")

    def test_zero_cycle_parallel_and_transit(self):
        populate(self.db, [-5, 0, 1, 2, 3, 4, 5],
                 [(11, -5, 0, TAG, 0), (12, 0, -5, TAG, 0), (13, 1, 0, TAG, 0),
                  (-2, -5, 0, TAG, 0), (2, 0, 2, TAG, 1), (-9, 0, 2, TAG, 1),
                  (15, 2, 3, TAG, 2), (14, 1, 4, TAG, 1), (10, 4, 3, TAG, 2)])
        seeds = [1, 0, -5, -5, 99]
        # At 2, the backup must pass through source 0. At 3, source 1
        # reaches the same total cost with fewer hops and replaces it.
        self.assertEqual(nearest_two_sources(self.db, seeds, [0, 2, 3, 5, 99]), [
            NearestPair(Nearest(0, 0, 0, 0), Nearest(0, -5, 0, 1)),
            NearestPair(Nearest(2, 0, 1, 1), Nearest(2, -5, 1, 2)),
            NearestPair(Nearest(3, 0, 3, 2), Nearest(3, 1, 3, 2)), None, None])
        two = RoutePair(Route(1, (0, -9, 2)), Route(1, (-5, -2, 0, -9, 2)))
        self.assertEqual(nearest_two_paths(self.db, seeds, [2, 3, 2]), [
            two, RoutePair(Route(3, (0, -9, 2, 15, 3)), Route(3, (1, 14, 4, 10, 3))), two])
        self.assertEqual(nearest_two_paths(self.db, [0, 0, 99], [2, 5]),
                         [RoutePair(Route(1, (0, -9, 2)), None), None])
        self.assertEqual(nearest_two_sources(self.db, [5, 5]), [NearestPair(Nearest(5, 5, 0, 0), None)])

    def test_boundaries_and_limits(self):
        db = self.db
        self.assertEqual(nearest_two_paths(db, [0], [1]), [None])
        populate(db, [0, 1, 2, 3, 4], [(i, i, i+1, TAG, MAX) for i in range(4)])
        sources = [0, 1]
        answer = NearestPair(Nearest(4, 1, MAX*3, 3), Nearest(4, 0, MAX*4, 4))
        self.assertEqual(nearest_two_sources(db, sources, [4], max_cost=MAX*4, max_rows=9), [answer])
        self.assertEqual(nearest_two_sources(db, sources, [4], max_cost=MAX*4-1),
                         [NearestPair(answer.primary, None)])
        self.assertEqual(nearest_two_sources(db, sources, [4], max_cost=MAX*3-1), [None])
        self.assertEqual(nearest_two_sources(db, [], [4, 88]), [None, None])
        self.assertEqual(nearest_two_sources(db, [99]), [])
        self.assertEqual(nearest_two_paths(db, sources, []), [])
        self.assertEqual(nearest_two_paths(db, [77], [4], max_output_ids=0), [None])
        with self.assertRaises(ValueError):
            nearest_two_paths(db, sources, None)
        with self.assertRaises(ValueError):
            nearest_two_sources(db, sources, max_targets=4)
        self.assertEqual(len(nearest_two_sources(db, sources, max_targets=5)), 5)
        for fn in (nearest_two_sources, nearest_two_paths):
            for bad in ([True], [None], [MIN-1], [1.5], [MAX+1]):
                with self.assertRaises(ValueError):
                    fn(db, bad, [4])
            for name, value in (("max_sources", 1), ("max_targets", 1), ("max_rows", 8),
                                ("max_cost", -1), ("direction", "bad"), ("max_sources", False)):
                with self.assertRaises(ValueError):
                    fn(db, sources, [4, 4], **{name: value})
        with self.assertRaisesRegex(ValueError, "max_output_ids"):
            nearest_two_paths(db, sources, [4, 0, 4], max_output_ids=32)
        rows = nearest_two_paths(db, sources, [4, 0, 4], max_output_ids=33)
        self.assertEqual(rows[1], RoutePair(Route(0, (0,)), None))
        self.assertEqual((rows[2].primary.cost, rows[2].backup.cost), (3*MAX, 4*MAX))

    def test_small_target_batches_against_pair_queries(self):
        # A small subset of targets permits an early heap exit. Compare with
        # an independent batch for every (source, target), including ties.
        rng = random.Random(49007)
        vs = rng.sample(range(-20000, 20000), 50)
        for trial in range(15):
            edges = [(eid, rng.choice(vs), rng.choice(vs), TAG, rng.choice((0, 0, 1, MAX)))
                     for eid in rng.sample(range(-800, 801), 260)]
            sources = rng.sample(vs, 24)
            goals = [rng.choice(vs), sources[0], vs[trial]]
            opts = dict(direction=("out", "in", "either")[trial % 3])
            self.db.execute("BEGIN")
            populate(self.db, vs, edges)
            pairs = [(s, v) for v in goals for s in sources]
            reference = cheapest_paths(self.db, pairs, backend="python", **opts)
            expected = []
            for i in range(0, len(reference), len(sources)):
                routes = [r for r in reference[i:i+len(sources)] if r]
                routes.sort(key=lambda r: (r.cost, len(r.ids), r.ids[0], r.ids[1::2]))
                expected.append(RoutePair(routes[0], routes[1] if len(routes) > 1 else None) if routes else None)
            self.assertEqual(nearest_two_paths(self.db, sources, goals, **opts), expected)
            self.db.execute("ROLLBACK")

    def test_simulate_each_outage(self):
        # Remove one source from eligibility, keeping all transit vertices.
        rng = random.Random(83001)
        vs = list(range(-8, 8))
        seeds = [-8, -4, 0, 4, 4, 89]
        targets = vs + [0, 3, 5, 68]
        for trial in range(12):
            edges = [(eid, rng.choice(vs), rng.choice(vs), TAG, rng.randrange(7))
                     for eid in range(-20, 20)]
            self.db.execute("BEGIN")
            populate(self.db, vs, edges)
            opts = dict(direction=("in", "out", "either")[trial % 3], max_cost=trial % 8)
            report = graph_coverage(self.db, seeds, targets, backup=True, details=True, **opts)
            self.assertEqual(report["requested"], len(targets))
            self.assertEqual(report["assigned"] - report["protected"], len(report["without_backup_targets"]))
            self.assertEqual(report["protected"], sum(x["requests"] for x in report["transfers"]))
            for group in report["by_source"]:
                failed = group["source"]
                owners = [s for s in seeds if s != failed]
                after = nearest_sources(self.db, owners, targets, **opts)
                extra = lost = rerouted = 0
                for before, backup, new in zip(report["assignments"], report["backups"], after):
                    changed = before and before["source"] == failed
                    self.assertEqual(backup if changed else before, new._asdict() if new else None)
                    if changed:
                        if new is None:
                            lost += 1
                        else:
                            rerouted += 1
                            extra += new.cost - before["cost"]
                self.assertEqual((group["lost"], group["reassigned"], group["extra_cost"]),
                                 (lost, rerouted, extra))
            self.db.execute("ROLLBACK")

    def test_coverage_cost_and_order(self):
        populate(self.db, [1, 2, 3, 4, 5], [(1, 1, 3, TAG, 1), (2, 2, 3, TAG, MAX),
                 (3, 2, 4, TAG, 2), (4, 1, 4, TAG, 2), (5, 1, 5, TAG, 7)])
        report = graph_coverage(self.db, [2, 1, 1], [3, 4, 5, 98, 3, 5], backup=True)
        self.assertEqual(report["protected"], 3)
        self.assertEqual(report["unassigned_targets"], [98])
        self.assertEqual(report["without_backup_targets"], [5, 5])
        self.assertEqual(report["transfers"], [
            dict(source=1, backup=2, requests=3, extra_cost=2*(MAX-1))])
        self.assertEqual(report["by_source"][0]["lost"], 2)
        self.assertNotIn("backups", report)
        with self.assertRaises(ValueError):
            graph_coverage(self.db, [1], [2], backup=1)

    def test_visible_negative_and_rollback(self):
        db = self.db
        populate(db, [1, 2, 3], [(1, 1, 2, TAG, 0), (2, 3, 3, None, -1), (3, 1, 4, TAG, -1)])
        for seeds in ([1, 2], [99]):
            with self.assertRaises(ValueError):
                nearest_two_sources(db, seeds, [2])
        db.execute("BEGIN")
        db.execute("DELETE FROM graph_vertex WHERE id=3")
        expected = [NearestPair(Nearest(2, 2, 0, 0), Nearest(2, 1, 0, 1))]
        self.assertEqual(nearest_two_sources(db, [1, 2], [2]), expected)
        db.execute("ROLLBACK")
        self.assertEqual(nearest_two_sources(db, [1, 2], [2], min_weight=0), expected)
        with self.assertRaises(ValueError):
            nearest_two_paths(db, [1, 2], [2])


class SQLite(Common, unittest.TestCase):
    def connect(self):
        return sqlite3.connect(":memory:", isolation_level=None)


class Portable(unittest.TestCase):
    def test_aggregate_html(self):
        from examples.graph_coverage_report import render_coverage
        with sqlite3.connect(":memory:") as db:
            for sql in DDL:
                db.execute(sql)
            populate(db, [1, 2, 300001], [(1, 1, 300001, TAG, 1), (2, 2, 300001, TAG, 8)])
            with self.assertRaises(ValueError):
                render_coverage(graph_coverage(db, [1], [300001]))
            report = graph_coverage(db, [1, 2], [300001, 999999], details=True, backup=True)
            report["by_source"][0]["extra_cost"] = 2**60+1
            text = render_coverage(report)
            self.assertNotIn("300001", text)
            self.assertNotIn("999999", text)
            self.assertNotIn("@@", text)
            payload = json.loads(text.split('id="data">')[1].split("</script>")[0])
            self.assertEqual(payload["groups"][0]["extra"], "1,152,921,504,606,846,977")
            self.assertEqual(payload["groups"][0]["transfers"], [[2, 1, "7"]])
            empty = render_coverage(graph_coverage(db, [99], [300001], backup=True))
            self.assertIn('"groups":[]', empty)

    def test_one_projection_and_bounded_iterators(self):
        class Spy:
            calls = 0

            def execute(self, sql, params):
                self.calls += 1
                return [(0, 1, 0, 0, None), (0, 2, 0, 0, None), (1, 4, 1, 2, 5)]

        db = Spy()
        self.assertEqual(nearest_two_sources(db, [], [1]), [None])
        self.assertEqual(nearest_two_paths(db, [2], []), [])
        for name in ("sources", "targets"):
            stream = count()
            with self.assertRaises(ValueError):
                nearest_two_paths(db, stream if name == "sources" else [1],
                                  stream if name == "targets" else [2], **{"max_"+name: 2})
            self.assertEqual(next(stream), 3)
        self.assertEqual(db.calls, 0)
        self.assertEqual(nearest_two_paths(db, [2, 1], [2, 2]),
                         [RoutePair(Route(0, (2,)), Route(5, (1, 4, 2)))] * 2)
        self.assertEqual(db.calls, 1)


@unittest.skipUnless(dsadb, "requires the dsadb module")
class Native(Common, unittest.TestCase):
    def connect(self):
        db = dsadb.connect()
        self.assertTrue(hasattr(db, "graph_nearest_two_sources"))
        return db

    def test_raw_binding(self):
        sql = "SELECT 0,1,1,1,1 UNION ALL SELECT 0,2,1,1,1 UNION ALL SELECT 1,8,2,1,?"
        db = self.db
        self.assertEqual(db.graph_nearest_two_sources(sql, [1, 2], params=[3]),
                         [((1, 1, 0, 0), (1, 2, 3, 1)), ((2, 2, 0, 0), None)])
        self.assertEqual(db.graph_nearest_two_paths(sql, [1, 2], [1, 2, 99], params=[0]),
                         [((0, (1,)), (0, (2, 8, 1))), ((0, (2,)), None), None])
        self.assertEqual(db.graph_nearest_two_paths("no SQL", [], [1]), [None])
        self.assertEqual(db.graph_nearest_two_sources("no SQL", [2], []), [])
        for arg in ("sources", "targets"):
            stream = count()
            opts = {"sources": [1], "targets": [1], arg: stream, "max_"+arg: 3}
            with self.assertRaisesRegex(ValueError, "max_"+arg):
                db.graph_nearest_two_sources(sql, **opts)
            self.assertEqual(next(stream), 4)
        with self.assertRaises(ValueError):
            db.graph_nearest_two_paths(sql, [1], None)
        with self.assertRaises(dsadb.Error):
            db.graph_nearest_two_sources("DELETE FROM graph_vertex RETURNING 0,id,1,1,1", [1])
        with self.assertRaises(dsadb.Error):
            db.graph_nearest_two_sources("SELECT 0,0,0,0", [1])

        def close():
            db.close()
            yield 1

        with self.assertRaises(dsadb.Error) as ex:
            db.graph_nearest_two_paths(sql, [1, 2], close())
        self.assertEqual(ex.exception.sqlstate, "08003")

    def test_permissions_and_visible_backups(self):
        db = self.db
        populate(db, [1, 2, 3, 4, 5], [(1, 1, 5, None, 1), (2, 2, 5, None, 2),
                 (3, 3, 5, None, 3), (4, 4, 5, None, 4)])
        sources = [4, 3, 2, 1]
        for sql in ("CREATE ROLE ann", "GRANT SELECT ON graph_vertex TO ann",
                    "GRANT SELECT ON graph_edge TO ann", "ALTER TABLE graph_vertex ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE graph_edge ENABLE ROW LEVEL SECURITY", "CREATE POLICY vs ON graph_vertex USING (id<>2)",
                    "CREATE POLICY es ON graph_edge USING (id<>3)"):
            db.execute(sql)
        self.assertEqual(nearest_two_sources(db, sources, [5])[0].backup.source, 2)
        db.execute("SET SESSION AUTHORIZATION ann")
        report = graph_coverage(db, sources, [5, 2, 99], backup=True, details=True)
        self.assertEqual(report["unassigned_targets"], [2, 99])
        self.assertEqual(report["transfers"], [dict(source=1, backup=4, requests=1, extra_cost=3)])
        self.assertEqual(nearest_two_paths(db, sources, [5, 2]),
                         [RoutePair(Route(1, (1, 1, 5)), Route(4, (4, 4, 5))), None])
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        db.execute("REVOKE SELECT ON graph_edge FROM ann")
        db.execute("SET SESSION AUTHORIZATION ann")
        for fn in (nearest_two_sources, nearest_two_paths):
            with self.assertRaises(dsadb.Error) as ex:
                fn(db, sources, [5])
            self.assertEqual(ex.exception.sqlstate, "42501")

    def test_pinned_reader(self):
        with tempfile.TemporaryDirectory() as work:
            folder = str(Path(work) / "live")
            with dsadb.connect(live=folder) as db:
                for sql in DDL:
                    db.execute(sql)
                populate(db, [1, 2, 3], [(1, 2, 3, TAG, 4)])
                db.vacuum_indexed()
            with dsadb.connect(live=folder, paged_write=True, write_memory=32) as db:
                with dsadb.connect(live=folder, reader=True) as old:
                    db.execute("INSERT INTO graph_edge VALUES(2,1,3,NULL,1)")
                    self.assertEqual(nearest_two_sources(db, [1, 2], [3]),
                                     [NearestPair(Nearest(3, 1, 1, 1), Nearest(3, 2, 4, 1))])
                    self.assertEqual(nearest_two_sources(old, [1, 2], [3]),
                                     [NearestPair(Nearest(3, 2, 4, 1), None)])

    def test_limited_memory_and_reuse(self):
        from bench.graph_api import fixture
        ids = [(i*100000007) % 2147483647 - 1073741824 for i in range(4096)]
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / "scattered.dsix"
            fixture(path, ids, 64 << 20)
            with dsadb.connect(snapshot=str(path), memory_limit=2560 << 10) as db:
                rows = nearest_two_sources(db, ids[::64], ids*5, backend="native")
                self.assertEqual(len(rows), len(ids)*5)
                for i, row in enumerate(rows):
                    self.assertEqual(row.primary.cost, i % 64)
                    if i % len(ids) < 64:
                        self.assertIsNone(row.backup)
                    else:
                        self.assertEqual(row.backup.cost, 64 + i % 64)
                        self.assertEqual(row.backup.source, ids[i % len(ids) - i % 64 - 64])
                with self.assertRaises(dsadb.Error) as ex:
                    nearest_two_paths(db, ids[::64], ids*5, backend="native")
                self.assertEqual(ex.exception.status, "LIMIT")
                self.assertEqual(nearest_two_sources(db, ids[::64], ids[-1:]), rows[-1:])

    def test_demo_network(self):
        script = Path(__file__).resolve().parents[1] / "examples" / "graph_coverage.py"

        def run(*options, code=0):
            p = subprocess.run([sys.executable, "-B", str(script), "--demo-network", *options],
                               text=True, capture_output=True)
            self.assertEqual(p.returncode, code, p.stderr)
            return p.stdout

        html = run("--html", "--backend", "native")
        self.assertEqual(html, run("--html", "--backend", "python"))
        self.assertEqual(html, run("--html", "--require-backup", code=3))
        self.assertEqual(run("--details", "--html", code=2), "")
        summary = json.loads(run("--backup", "--backend", "native"))
        self.assertEqual((summary["requested"], summary["assigned"], summary["protected"]), (77, 74, 63))
        self.assertEqual(sum(r["lost"] for r in summary["by_source"]), 11)

    def test_coverage_cli(self):
        script = Path(__file__).resolve().parents[1] / "examples" / "graph_coverage.py"

        def run(*options, code=0):
            p = subprocess.run([sys.executable, "-B", str(script), "--demo", *options],
                               text=True, capture_output=True)
            self.assertEqual(p.returncode, code, p.stderr)
            return json.loads(p.stdout)

        self.assertNotIn("protected", run())
        report = run("--require-backup", "--details", code=3)
        self.assertEqual(report["protected"], 1)
        self.assertEqual(report["backups"][0]["source"], 10)
        self.assertEqual(report["transfers"], [dict(source=20, backup=10, requests=1, extra_cost=4)])
        run("--target", "30", "--require-backup")
        report = run("--target", "30", "--max-cost", "5", "--require-backup", code=3)
        self.assertEqual(report["without_backup_targets"], [30])
        run("--target", "30", "--max-cost", "5", "--backup", "--require-all")


if __name__ == "__main__":
    unittest.main(verbosity=2)
