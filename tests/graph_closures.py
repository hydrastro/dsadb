"""Closure filters and comparisons against independently rebuilt graphs."""
from contextlib import closing
from itertools import combinations, count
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
from examples.graph_audit import compare_audits, graph_audit
from examples.graph_closures import Closures
from examples.graph_components import weakly_connected_components
from examples.graph_coverage import graph_coverage
from examples.graph_dependencies import dependency_plan, strongly_connected_components
from examples.graph_impact import graph_impact
from examples.graph_impact_report import render_impact
from examples.graph_queries import component_count, component_sizes, components, connected
from examples.graph_resilience import resilience
from examples.graph_risk import rank_closures
from examples.graph_weighted import (Change, Nearest, PathChange, Route, cheapest_path, cheapest_paths,
                                     compare_paths, compare_sources, costs_from, minimum_costs, nearest_paths,
                                     nearest_sources, nearest_two_paths, nearest_two_sources)
try:
    import dsadb
except ImportError:
    dsadb = None


def rebuild(vertices, edges, closed):
    remaining = set(vertices) - set(closed.vertices)
    surviving = [edge for edge in edges if edge[0] not in closed.edges
                 and edge[1] in remaining and edge[2] in remaining]
    db = sqlite3.connect(":memory:")
    for sql in DDL:
        db.execute(sql)
    populate(db, sorted(remaining), surviving)
    return db, remaining, surviving


class Common:
    def setUp(self):
        self.db = self.connect()
        self.addCleanup(self.db.close)
        for sql in DDL:
            self.db.execute(sql)

    def test_rebuilt_graphs(self):
        rng = random.Random(20261216)
        vs = [MIN, -9, 0, 1, 4, 6, MAX]
        ends = vs + [93]
        for trial in range(24):
            rng.shuffle(vs)
            edges = [(eid, rng.choice(ends), rng.choice(ends), rng.choice([None, TAG]),
                      rng.choice([None, 0, 0, 1, 3, MAX])) for eid in rng.sample(range(-24, 25), 18)]
            sources = rng.sample(vs, 4) + [vs[0], 93]
            goals = ends + ends[2:4]
            pairs = [(rng.choice(ends), v) for v in goals] + [(0, 0), (93, 93)]
            closed = Closures(vertices=rng.sample(ends, trial % 4) + [777],
                              edges=[e[0] for e in edges[:trial % 8]] + [888])
            self.db.execute("BEGIN")
            populate(self.db, vs, edges)
            reference, rem, surviving = rebuild(vs, edges, closed)
            with closing(reference):
                report = compare_audits(self.db, closures=closed, details=True)
                self.assertEqual(report["before"], graph_audit(self.db, details=True))
                self.assertEqual(report["after"], graph_audit(reference, details=True))
                self.assertEqual(report["after"], graph_audit(self.db, closures=closed, details=True))
                for fn in (dependency_plan, weakly_connected_components, strongly_connected_components, resilience):
                    self.assertEqual(fn(self.db, closures=closed), fn(reference))
                for mode in ("weak", "strong"):
                    prior = dict(report["before"][mode + "_labels"])
                    active = dict(report["after"][mode + "_labels"])
                    lost = sum(prior[a] == prior[b] and active[a] != active[b] for a, b in combinations(rem, 2))
                    self.assertEqual(report["changes"][mode + "_separated_pairs"], lost)
                    for fn, args in ((components, ()), (component_sizes, ()), (component_count, ()),
                                     (connected, (pairs,))):
                        self.assertEqual(fn(self.db, *args, closures=closed, mode=mode),
                                         fn(reference, *args, mode=mode))
                for direction in ("out", "in", "either"):
                    for filt in ({}, {"edge_tag": TAG}, {"min_weight": 1}, {"max_cost": 0}):
                        opts = dict(direction=direction, **filt)
                        with self.subTest(trial=trial, options=opts):
                            for fn, args in ((costs_from, (vs[0],)), (cheapest_paths, (pairs,)),
                                             (minimum_costs, (pairs,)), (nearest_sources, (sources,)),
                                             (nearest_paths, (sources, goals)), (nearest_two_sources, (sources,)),
                                             (nearest_two_paths, (sources, goals))):
                                self.assertEqual(fn(self.db, *args, closures=closed, **opts),
                                                 fn(reference, *args, **opts))
                            paths = compare_paths(self.db, reversed(sources), goals, closures=closed, **opts)
                            rows = compare_sources(self.db, sources, iter(goals), closures=closed, **opts)
                            for fn, single in ((compare_paths, nearest_two_paths), (compare_sources, nearest_two_sources)):
                                both = fn(self.db, sources, iter(goals), closures=closed, backup=True, **opts)
                                self.assertEqual([x.before for x in both], single(self.db, sources, goals, **opts))
                                self.assertEqual([x.after for x in both], single(reference, sources, goals, **opts))
                            for v, path, row in zip(goals, paths, rows):
                                for j, (vertices, es) in enumerate(((vs, edges), (rem, surviving))):
                                    routes = [oracle(vertices, es, s, v, **opts) for s in set(sources)]
                                    best = min((r for r in routes if r is not None), default=None,
                                               key=lambda r: (r.cost, len(r.ids), r.ids[0], r.ids[1::2]))
                                    label = Nearest(v, best.ids[0], best.cost, len(best.ids)//2) if best else None
                                    self.assertEqual(path[j], best)
                                    self.assertEqual(row[j], label)
            self.db.execute("ROLLBACK")

    def test_rank_single_failures(self):
        vs = [MIN, -9, 0, 4, 6, MAX]
        seeds = [MIN, 0, 6, 6, 77]
        goals = [*vs, 77, 4, 4]
        rng = random.Random(4809)
        candidates = Closures(vertices=[0, 4, 6, 77], edges=[0, -3, 5, 6, 55])
        for trial in range(10):
            self.db.execute("BEGIN")
            edges = [(eid, rng.choice(vs), rng.choice(vs), rng.choice([None, TAG]),
                      rng.choice([None, 0, 1, 2, MAX])) for eid in range(-8, 10)]
            populate(self.db, vs, edges)
            for direction in ("out", "in", "either"):
                opts = dict(direction=direction, edge_tag=TAG if trial % 2 else None,
                            max_cost=None if trial % 3 else 2)
                result = rank_closures(self.db, iter(seeds), iter(goals), candidates=candidates, **opts)
                expected = []
                for kind, ids in (("vertex", candidates.vertices), ("edge", candidates.edges)):
                    for ident in ids:
                        closed = Closures(vertices=[ident]) if kind == "vertex" else Closures(edges=[ident])
                        ref = graph_impact(self.db, seeds, goals, closures=closed, backup=True, **opts)
                        self.assertEqual(ref["assigned_before"], result["assigned_before"])
                        self.assertEqual(ref["protected_before"], result["protected_before"])
                        expected.append(dict(kind=kind, id=ident, lost=len(ref["lost_targets"]),
                                             newly_exposed=len(ref["newly_exposed_targets"]),
                                             lost_both=len(ref["lost_both_targets"]),
                                             changed_source=ref["changed_source"], higher_cost=ref["higher_cost"],
                                             extra_cost=ref["extra_cost"]))
                expected.sort(key=lambda r: (-r["lost"], -r["newly_exposed"], -r["extra_cost"],
                                             -r["changed_source"], r["kind"], r["id"]))
                self.assertEqual(result["ranking"], expected)
            self.db.execute("ROLLBACK")

    def test_audit_survivors(self):
        populate(self.db, [-5, 0, 2, 3], [(7, -5, 0, TAG, 1), (8, 0, 2, TAG, 1),
                                        (9, 2, 3, TAG, 1), (10, 3, 0, TAG, 1)])
        report = compare_audits(self.db, closures=Closures(vertices=[0]))
        self.assertEqual(report["changes"], dict(surviving_vertices=3, weak_separated_pairs=2,
                         strong_separated_pairs=1, new_bridges=[9], new_vertex_cuts=[], newly_runnable=[2, 3]))
        self.assertTrue(report["after"]["acyclic"])
        self.assertFalse(report["before"]["acyclic"])
        split = compare_audits(self.db, closures=Closures(edges=[10]))["changes"]
        self.assertEqual(split["new_vertex_cuts"], [2])
        self.assertEqual(split["new_bridges"], [8, 9])
        for closed in (Closures(), Closures(vertices=[-5]), Closures(vertices=[-5, 0, 2, 3])):
            changes = compare_audits(self.db, closures=closed)["changes"]
            self.assertEqual(changes["weak_separated_pairs"], 0)
            self.assertEqual(changes["strong_separated_pairs"], 0)
        with self.assertRaises(ValueError):
            compare_audits(self.db, closures=Closures(vertices=[0]), max_rows=7)

    def test_transit_vertex_and_parallel_edges(self):
        db = self.db
        populate(db, [1, 2, 3, 4, 5], [(2, 1, 2, TAG, 0), (3, 2, 3, TAG, 1),
                 (-4, 2, 3, TAG, 1), (4, 1, 3, TAG, 9), (5, 4, 3, TAG, 5)])
        closed = Closures(vertices=[2])
        sources = [1, 4]
        self.assertEqual(compare_paths(db, sources, [3, 2, 5], closures=closed),
                         [PathChange(Route(1, (1, 2, 2, -4, 3)), Route(5, (4, 5, 3))),
                          PathChange(Route(0, (1, 2, 2)), None), PathChange(None, None)])
        self.assertEqual(nearest_two_paths(db, sources, [3], closures=closed)[0].backup,
                         Route(9, (1, 4, 3)))
        self.assertEqual(cheapest_path(db, 1, 3, closures=Closures(edges=[-4])), Route(1, (1, 2, 2, 3, 3)))
        self.assertEqual(cheapest_path(db, 3, 2, direction="in", closures=Closures(edges=[2])),
                         Route(1, (3, -4, 2)))
        self.assertEqual(connected(db, [(2, 2), (1, 3), (4, 5)], closures=closed), [None, True, False])
        self.assertEqual(components(db, closures=Closures(vertices=range(1, 6))), [])
        self.assertEqual(cheapest_path(db, 1, 3), Route(1, (1, 2, 2, -4, 3)))

    def test_bounds_and_empty(self):
        db = self.db
        closed = Closures(vertices=[0, 0, 0], edges=[1, 1])
        self.assertEqual(compare_sources(db, [1], [2], closures=closed), [Change(None, None)])
        populate(db, [0, 1, 2, 3], [(i, i, i+1, TAG, MAX) for i in range(3)])
        self.assertEqual(compare_sources(db, [0], [3], closures=closed),
                         [Change(Nearest(3, 0, 3*MAX, 3), None)])
        self.assertEqual(compare_sources(db, [], [2, 3], closures=closed), [Change(None, None)]*2)
        self.assertEqual(compare_paths(db, [0], [], closures=closed), [])
        self.assertEqual(compare_paths(db, [], [3], closures=closed), [PathChange(None, None)])
        with self.assertRaises(ValueError):
            nearest_sources(db, [0], closures=closed, max_rows=6)
        with self.assertRaises(ValueError):
            components(db, closures=closed, max_rows=6)
        with self.assertRaises(ValueError):
            compare_paths(db, [0], [3, 3], closures=closed, max_output_ids=13)
        self.assertEqual(len(compare_paths(db, [0], [3, 3], closures=closed, max_output_ids=14)), 2)
        self.assertEqual(compare_paths(db, [0], [0], closures=Closures(), max_output_ids=2),
                         [PathChange(Route(0, (0,)), Route(0, (0,)))])
        with self.assertRaises(ValueError):
            compare_paths(db, [0], [3], closures=Closures(), max_output_ids=13)
        for fn in (compare_paths, compare_sources):
            for bad in (None, {}, [1], 0):
                with self.assertRaises(ValueError):
                    fn(db, [0], [3], closures=bad)
            with self.assertRaises(ValueError):
                fn(db, [0], None, closures=closed)
            with self.assertRaises(ValueError):
                fn(db, [0], count(), max_targets=2, closures=closed)

    def test_impact_counts_and_paths(self):
        db = self.db
        populate(db, [1, 2, 3, 4, 5, 6, 7], [
            (10, 1, 3, TAG, 0), (11, 1, 3, TAG, 0), (12, 1, 4, TAG, 1),
            (13, 2, 4, TAG, 3), (14, 1, 5, TAG, 17), (15, 2, 6, TAG, 2),
            (16, 2, 6, TAG, 8)])
        closed = Closures(vertices=[5, 5], edges=[10, 12, 15, 999])
        targets = [3, 4, 5, 6, 7, 42, 4]
        report = graph_impact(db, [1, 2], iter(targets), closures=closed, details=True, routes=True)
        self.assertEqual((report["requested"], report["assigned_before"], report["assigned_after"]), (7, 5, 4))
        self.assertEqual(report["unassigned_before"], [7, 42])
        self.assertEqual(report["lost_targets"], [5])
        self.assertEqual(report["changed_labels"], 3)
        self.assertEqual(report["changed_routes"], 4)
        self.assertEqual(report["changed_source"], 2)
        self.assertEqual(report["higher_cost"], 3)
        self.assertEqual(report["extra_cost"], 10)
        self.assertEqual(report["changes"][0]["before_ids"], (1, 10, 3))
        self.assertEqual(report["changes"][0]["after_ids"], (1, 11, 3))
        self.assertEqual(report["transfers"], [dict(source=1, destination=2, requests=2, extra_cost=4)])
        self.assertEqual(report["by_source"][1]["gained"], 2)
        self.assertEqual(report["by_source"][1]["extra_cost"], 6)
        self.assertEqual(report["vertex_ids_requested"], 1)
        self.assertEqual(report["edge_ids_requested"], 4)
        html = render_impact(report)
        self.assertIn("Different route IDs", html)
        self.assertNotIn("before_ids", html)
        self.assertNotIn("lost_targets", html)
        self.assertEqual(html.count("<details"), 2)
        simple = graph_impact(db, [1, 2], targets, closures=closed)
        for key in simple:
            self.assertEqual(report[key], simple[key])
        self.assertNotIn("changes", simple)
        self.assertNotIn("changed_routes", simple)
        coverage = graph_coverage(db, [1, 2], targets, closures=closed, backup=True)
        self.assertEqual(coverage["assigned"], report["assigned_after"])
        self.assertEqual(coverage["unassigned_targets"], [5, 7, 42])
        self.assertEqual(coverage["protected"], 0)
        with self.assertRaises(ValueError):
            graph_impact(db, [1], [4], closures=closed, routes=True, max_output_ids=2)

    def test_backup_impact(self):
        populate(self.db, [1, 2, 3, 4, 5, 6, 7], [
            (10, 1, 3, TAG, 1), (11, 2, 3, TAG, 2),
            (12, 1, 5, TAG, 1), (13, 2, 5, TAG, 2), (14, 4, 5, TAG, 3),
            (15, 1, 6, TAG, 1), (16, 2, 6, TAG, 2), (17, 4, 7, TAG, 2)])
        closed = Closures(vertices=[1], edges=[16])
        seeds = [1, 2, 2, 4]
        requests = [3, 3, 5, 6, 7, 99]
        opts = dict(closures=closed, backup=True)
        report = graph_impact(self.db, iter(seeds), iter(requests), **opts, routes=True, details=True)
        self.assertEqual((report["protected_before"], report["protected_after"]), (4, 1))
        self.assertEqual(report["newly_exposed_targets"], [3, 3])
        self.assertEqual(report["lost_both_targets"], [6])
        self.assertEqual(report["lost_targets"], [6])
        self.assertEqual(report["unassigned_before"], [99])
        self.assertEqual(report["by_source"][0]["lost_both"], 1)
        self.assertEqual(report["by_source"][0]["newly_exposed"], 2)
        self.assertEqual(report["changes"][2]["backup_before_ids"], (2, 13, 5))
        self.assertEqual(report["changes"][2]["backup_after_ids"], (4, 14, 5))
        self.assertIsNone(report["changes"][0]["backup_after_ids"])
        self.assertEqual(report["changes"][0]["after_ids"], (2, 11, 3))
        self.assertIn("Two sources after", render_impact(report))
        summary = graph_impact(self.db, seeds, requests, **opts)
        for key in summary:
            self.assertEqual(summary[key], report[key])
        with self.assertRaises(ValueError):
            compare_paths(self.db, seeds, [5], max_output_ids=11, **opts)
        item, = compare_paths(self.db, seeds, [5], max_output_ids=12, **opts)
        self.assertEqual(item.after.backup, Route(3, (4, 14, 5)))
        self.assertEqual(compare_paths(self.db, [], [5], **opts), [(None, None)])
        self.assertEqual(compare_sources(self.db, seeds, [], **opts), [])
        with self.assertRaises(ValueError):
            compare_sources(self.db, seeds, [5], closures=closed, backup=1)

    def test_all_vertices_closed(self):
        db = self.db
        populate(db, [MIN, 0, MAX], [(4, MIN, MAX, TAG, 2)])
        closed = Closures(vertices=[MIN, 0, MAX])
        self.assertEqual(compare_paths(db, [MIN], [MAX], closures=closed),
                         [PathChange(Route(2, (MIN, 4, MAX)), None)])
        self.assertIsNone(compare_paths(db, [MIN, MAX], [MAX], closures=closed, backup=True)[0].after)
        self.assertEqual(nearest_two_paths(db, [MIN], [MAX, 0], closures=closed), [None, None])
        self.assertEqual(costs_from(db, MIN, closures=closed), [])
        self.assertEqual(minimum_costs(db, [(0, 0)], closures=closed), [None])
        self.assertEqual(connected(db, [(MAX, MAX)], mode="strong", closures=closed), [None])
        self.assertEqual(component_sizes(db, mode="strong", closures=closed), [])
        self.assertEqual(component_count(db, mode="weak", closures=closed), 0)

    def test_weight_validation_and_rollback(self):
        db = self.db
        populate(db, [1, 2, 3], [(1, 1, 2, TAG, 2), (2, 3, 3, TAG, -1), (3, 77, 3, TAG, -3)])
        for closed in (Closures(edges=[2]), Closures(vertices=[3])):
            self.assertEqual(minimum_costs(db, [(1, 2)], closures=closed), [2])
            with self.assertRaises(ValueError):
                compare_sources(db, [1], [2], closures=closed)
        db.execute("BEGIN")
        db.execute("DELETE FROM graph_vertex WHERE id=3")
        self.assertEqual(compare_sources(db, [1], [2], closures=Closures(edges=[1])),
                         [Change(Nearest(2, 1, 2, 1), None)])
        db.execute("ROLLBACK")
        with self.assertRaises(ValueError):
            costs_from(db, 1, closures=Closures())


class SQLite(Common, unittest.TestCase):
    def connect(self):
        return sqlite3.connect(":memory:", isolation_level=None)


class Inputs(unittest.TestCase):
    def test_caps(self):
        self.assertEqual(Closures(vertices=[MAX, MIN, MAX], edges=[0, -1]).vertices, (MIN, MAX))
        self.assertFalse(Closures(max_ids=0))
        for bad in ([True], [None], [MIN-1], [MAX+1], [1.0]):
            with self.assertRaises(ValueError):
                Closures(edges=bad)
        for limit in (True, 1.0, -1, None):
            with self.assertRaises(ValueError):
                Closures(max_ids=limit)
        stream = count()
        with self.assertRaisesRegex(ValueError, "max_ids"):
            Closures(vertices=[0, 0], edges=stream, max_ids=4)
        self.assertEqual(next(stream), 3)

    def test_single_read(self):
        class Spy:
            calls = 0

            def execute(self, sql, params):
                self.calls += 1
                return iter([(1, 4, 1, 2, 5), (0, 1, 0, 0, None), (0, 2, 0, 0, None)])

        spy = Spy()
        closed = Closures(edges=[4])
        self.assertEqual(compare_sources(spy, [], [1], closures=closed), [Change(None, None)])
        self.assertEqual(compare_paths(spy, [1], [], closures=closed), [])
        self.assertEqual(spy.calls, 0)
        self.assertEqual(compare_paths(spy, [1], [2, 2], closures=closed),
                         [PathChange(Route(5, (1, 4, 2)), None)]*2)
        self.assertEqual(spy.calls, 1)
        report = graph_impact(spy, [1, 2], [2], closures=closed, routes=True, backup=True)
        self.assertEqual(report["newly_exposed_targets"], [2])
        self.assertEqual(spy.calls, 2)

    def test_audit_single_read(self):
        class Spy:
            calls = 0

            def execute(self, sql, params):
                self.calls += 1
                return iter([(1, 4, 1, 2), (0, 1, None, None), (0, 2, None, None)])

        spy = Spy()
        for options in (dict(closures=None), dict(closures=Closures(), max_rows=None)):
            with self.assertRaises(ValueError):
                compare_audits(spy, **options)
        report = compare_audits(spy, closures=Closures(edges=[4]))
        self.assertEqual(spy.calls, 1)
        self.assertEqual(report["changes"]["weak_separated_pairs"], 1)

    def test_audit_command(self):
        script = Path(__file__).resolve().parents[1] / "examples" / "graph_audit.py"
        for options, code in (([], 3), (["--close-edge", "13"], 0), (["--max-rows", "2"], 1)):
            p = subprocess.run([sys.executable, "-B", str(script), "--demo", "--compare", "--require-dag",
                                *options], text=True, capture_output=True)
            self.assertEqual(p.returncode, code, p.stderr)
            if code == 0:
                report = json.loads(p.stdout)
                self.assertEqual(report["changes"]["newly_runnable"], [3, 4, 5])
                self.assertEqual(report["changes"]["new_bridges"], [12])
            if code == 1:
                self.assertFalse(p.stdout)

    def test_rank_limits_and_read_count(self):
        class Spy:
            calls = 0

            def execute(self, sql, params):
                self.calls += 1
                return iter([(1, 0, 1, 2, 0), (1, -3, 1, 2, 1), (1, 3, 1, 2, None),
                             (1, 5, 1, 4, 0), (0, 1, None, None, None), (0, 2, None, None, None)])

        spy = Spy()
        for opts in (dict(max_work=0), dict(max_rows=None), dict(max_targets=True),
                     dict(candidates=Closures(edges=[0, 2]), max_candidates=1), dict(candidates=[5])):
            with self.assertRaises(ValueError):
                rank_closures(spy, [1], [2], **opts)
        with self.assertRaises(ValueError):
            rank_closures(spy, [1], count(), max_targets=3)
        self.assertEqual(spy.calls, 0)
        report = rank_closures(spy, [1], [2], direction="either", max_candidates=2, max_work=24)
        self.assertEqual(spy.calls, 1)
        self.assertEqual(report["work"], 24)
        self.assertEqual([r["id"] for r in report["ranking"]], [0, -3])
        self.assertEqual(report["ranking"][0]["extra_cost"], 1)
        for opts in (dict(max_candidates=1), dict(max_work=23), dict(max_rows=5)):
            with self.assertRaises(ValueError):
                rank_closures(spy, [1], [2], direction="either", **opts)

    def test_rank_command(self):
        script = Path(__file__).resolve().parents[1] / "examples" / "graph_risk.py"

        def run(*opts, code=0):
            p = subprocess.run([sys.executable, "-B", str(script), "--demo-network", *opts],
                               text=True, capture_output=True)
            self.assertEqual(p.returncode, code, p.stderr)
            if code == 1:
                self.assertFalse(p.stdout)
                return
            return json.loads(p.stdout)["ranking"]

        roads = run()
        self.assertEqual(len(roads), 116)
        self.assertEqual((roads[0]["id"], roads[0]["lost"]), (26, 5))
        top = run("--edge", "1", "--vertex", "5002", "--vertex", "202", "--require-no-loss", code=3)
        self.assertEqual([(r["id"], r["lost"], r["newly_exposed"]) for r in top],
                         [(202, 5, 21), (5002, 5, 0), (1, 2, 0)])
        run("--max-candidates", "115", code=1)
        run("--edge", "1", "--edge", "1", "--max-candidates", "1", code=1)

    def test_legacy_backend_and_malformed_rows(self):
        class Old:
            def graph_nearest_sources(self, *args, **kwargs):
                raise AssertionError("an old module must never ignore exclusions")

            def execute(self, sql, params):
                return [(0, 1, 0, 0, None)]

        closed = Closures(vertices=[1])
        self.assertEqual(nearest_sources(Old(), [1], closures=closed), [])
        with self.assertRaises(RuntimeError):
            nearest_sources(Old(), [1], closures=closed, backend="native")

        class Duplicate:
            def execute(self, sql, params):
                return [(0, 1, 0, 0, None)]*2

        with self.assertRaises(ValueError):
            nearest_sources(Duplicate(), [1], closures=closed)
        with self.assertRaises(ValueError):
            graph_impact(Old(), [1], [], closures=closed, max_sources=None)

@unittest.skipUnless(dsadb, "requires the dsadb module")
class Native(Common, unittest.TestCase):
    def connect(self):
        db = dsadb.connect()
        self.assertTrue(hasattr(db, "graph_compare_sources"))
        return db


    def test_direct_sql(self):
        db = self.db
        sql = "SELECT 0,1,1,1,1 UNION ALL SELECT 0,2,1,1,1 UNION ALL SELECT 1,8,2,1,?"
        args = dict(closures=((), (8,)), params=[3])
        self.assertEqual(db.graph_compare_sources(sql, [2], [1, 2, 8], **args),
                         [((1, 2, 3, 1), None), ((2, 2, 0, 0), (2, 2, 0, 0)), (None, None)])
        self.assertEqual(db.graph_compare_paths(sql, [2], [1], **args), [((3, (2, 8, 1)), None)])
        self.assertEqual(db.graph_compare_two_paths(sql, [2, 1], [1], **args),
                         [(((0, (1,)), (3, (2, 8, 1))), ((0, (1,)), None))])
        with self.assertRaises(ValueError):
            db.graph_compare_two_sources(sql, [1, 2], [1], params=[3])
        self.assertEqual(db.graph_nearest_sources(sql, [2], [1], **args), [None])
        self.assertEqual(db.graph_weighted_costs(sql, [(2, 1)], **args), [None])
        self.assertEqual(db.graph_compare_paths("bad SQL", [], [1], closures=((), ())), [(None, None)])
        self.assertEqual(db.graph_compare_sources("bad SQL", [2], [], closures=((), ())), [])
        for bad in (None, [[], []], ((),), ((2, 1), ()), ((), (3, 3)), ((True,), ()), ((MAX+1,), ())):
            with self.assertRaises(ValueError):
                db.graph_compare_sources(sql, [2], [1], closures=bad, params=[3])
        for bad in ("SELECT 0,1,1,1,1 UNION ALL SELECT 0,1,1,1,1",
                    "DELETE FROM graph_vertex RETURNING 0,id,1,1,1", "SELECT 0,1,1,1"):
            with self.assertRaises(dsadb.Error):
                db.graph_compare_sources(bad, [2], [1], closures=((1,), ()))
        self.assertEqual(db.graph_compare_paths(sql, [2], [1], **args), [((3, (2, 8, 1)), None)])

        def close():
            db.close()
            yield 1

        with self.assertRaises(dsadb.Error) as ex:
            db.graph_compare_paths(sql, [2], close(), **args)
        self.assertEqual(ex.exception.sqlstate, "08003")

    def test_visibility(self):
        db = self.db
        populate(db, [1, 2, 3, 4], [(1, 1, 4, None, 1), (2, 2, 4, None, 2), (3, 3, 4, None, 3)])
        for sql in ("CREATE ROLE ann", "GRANT SELECT ON graph_vertex TO ann",
                    "GRANT SELECT ON graph_edge TO ann", "ALTER TABLE graph_vertex ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE graph_edge ENABLE ROW LEVEL SECURITY", "CREATE POLICY vs ON graph_vertex USING (id<>2)",
                    "CREATE POLICY es ON graph_edge USING (id<>3)"):
            db.execute(sql)
        seeds = [1, 2, 3]
        closed = Closures(edges=[1])
        self.assertEqual(compare_sources(db, seeds, [4], closures=closed)[0].after.source, 2)
        db.execute("SET SESSION AUTHORIZATION ann")
        self.assertEqual(compare_paths(db, seeds, [4, 2], closures=closed),
                         [PathChange(Route(1, (1, 1, 4)), None), PathChange(None, None)])
        self.assertEqual(compare_sources(db, seeds, [4], closures=Closures(edges=[3], vertices=[2])),
                         compare_sources(db, seeds, [4], closures=Closures(edges=[99], vertices=[98])))
        self.assertEqual(connected(db, [(2, 2), (1, 4)], closures=closed), [None, False])
        visible = rank_closures(db, seeds, [4])
        self.assertEqual([r["id"] for r in visible["ranking"]], [1])
        self.assertEqual(visible["ranking"][0]["lost"], 1)
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        db.execute("REVOKE SELECT ON graph_edge FROM ann")
        db.execute("SET SESSION AUTHORIZATION ann")
        with self.assertRaises(dsadb.Error) as ex:
            rank_closures(db, seeds, [4])
        self.assertEqual(ex.exception.sqlstate, "42501")
        for fn in (compare_paths, compare_sources):
            with self.assertRaises(dsadb.Error) as ex:
                fn(db, seeds, [4], closures=Closures(vertices=seeds))
            self.assertEqual(ex.exception.sqlstate, "42501")

    def test_pinned_view(self):
        closed = Closures(edges=[1])
        with tempfile.TemporaryDirectory() as work:
            folder = str(Path(work) / "live")
            with dsadb.connect(live=folder) as db:
                for sql in DDL:
                    db.execute(sql)
                populate(db, [1, 2, 3], [(1, 2, 3, TAG, 4)])
                db.vacuum_indexed()
            with dsadb.connect(live=folder, paged_write=True, write_memory=32) as db:
                with dsadb.connect(live=folder, reader=True) as old:
                    db.execute("INSERT INTO graph_edge VALUES(2,1,3,NULL,9)")
                    past = rank_closures(old, [1, 2], [3], candidates=closed)["ranking"][0]
                    now = rank_closures(db, [1, 2], [3], candidates=closed)["ranking"][0]
                    self.assertEqual((past["lost"], now["lost"], now["newly_exposed"]), (1, 0, 1))
                    primary = Nearest(3, 2, 4, 1)
                    self.assertEqual(compare_sources(old, [1, 2], [3], closures=closed), [Change(primary, None)])
                    self.assertEqual(compare_sources(db, [1, 2], [3], closures=closed),
                                     [Change(primary, Nearest(3, 1, 9, 1))])

    def test_memory_limit_and_retry(self):
        from bench.graph_api import fixture
        ids = [(i*100000007) % 2147483647 - 1073741824 for i in range(4096)]
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / "sparse.dsix"
            fixture(path, ids, 64 << 20)
            closed = Closures(vertices=ids[1::32], edges=range(6, 12288, 96))
            with dsadb.connect(snapshot=str(path), memory_limit=1792 << 10) as db:
                rows = compare_sources(db, ids[::64], ids, closures=closed, backend="native")
                self.assertEqual(len(rows), len(ids))
                self.assertEqual([r.before.cost for r in rows], [i % 64 for i in range(len(ids))])
                self.assertTrue(all(r.after is None for r in rows[1::32]))
                with self.assertRaises(dsadb.Error) as ex:
                    compare_paths(db, ids[::64], ids*5, closures=closed)
                self.assertEqual(ex.exception.status, "LIMIT")
                self.assertEqual(compare_sources(db, ids[::64], ids[:2], closures=closed), rows[:2])

    def test_command(self):
        script = Path(__file__).resolve().parents[1] / "examples" / "graph_coverage.py"

        def run(*options, code=0):
            p = subprocess.run([sys.executable, "-B", str(script), "--demo-network", *options],
                               text=True, capture_output=True)
            self.assertEqual(p.returncode, code, p.stderr)
            if code in (1, 2):
                self.assertFalse(p.stdout)
            return p.stdout

        scenario = ("--close-vertex", "202", "--close-vertex", "5002", "--close-edge", "1")
        html = run(*scenario, "--routes", "--html", "--backend", "native")
        self.assertEqual(html, run(*scenario, "--routes", "--html", "--backend", "python"))
        report = json.loads(run(*scenario, "--routes", "--require-all", code=3))
        self.assertEqual((report["assigned_before"], report["assigned_after"]), (74, 62))
        self.assertEqual((report["changed_routes"], report["extra_cost"]), (10, 61))
        self.assertEqual(len(report["changes"]), 77)
        self.assertNotIn("10000", html)
        self.assertEqual(json.loads(run(*scenario, "--backup"))["assigned"], 62)
        coverage = json.loads(run(*scenario, "--compare", "--require-backup", code=3))
        self.assertEqual((coverage["protected_before"], coverage["protected_after"]), (63, 37))
        self.assertEqual(len(coverage["lost_both_targets"]), 5)
        self.assertEqual(len(coverage["newly_exposed_targets"]), 21)
        self.assertIn("Backup coverage", run(*scenario, "--routes", "--backup", "--html"))
        self.assertEqual(json.loads(run("--compare", "--require-backup", "--target", "10002"))["protected_after"], 1)
        run(*scenario, "--max-closures", "2", code=1)
        run(*scenario, "--routes", "--max-output-ids", "1", code=1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
