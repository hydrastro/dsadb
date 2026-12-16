"""Native single-failure ranking, compared with two independent reference paths."""
from itertools import count
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest

import dsadb
from graph_components import DDL, MIN, MAX, TAG, populate
from examples._graph_input import graph_projection
from examples.graph_closures import Closures
from examples.graph_coverage import demo_network
from examples.graph_impact import graph_impact
from examples.graph_risk import rank_closures
from examples.graph_risk_report import render_risk


class Risk(unittest.TestCase):
    def setUp(self):
        self.db = dsadb.connect()
        self.addCleanup(self.db.close)
        for sql in DDL:
            self.db.execute(sql)

    def compare(self, sources, targets, **options):
        expected = rank_closures(self.db, sources, targets, backend="python", **options)
        got = rank_closures(self.db, iter(sources), iter(targets), backend="native", **options)
        self.assertEqual(got, expected)
        return got

    def test_scattered_ids_and_partial_batches(self):
        rng = random.Random(1271)
        vs = [MIN, MAX, 0, *rng.sample(range(-20000, 20000), 18)]
        choices = vs + [43]
        for trial in range(32):
            edges = [(eid, rng.choice(choices), rng.choice(choices), rng.choice([None, TAG]),
                      rng.choice([0, 0, 1, 3, 5, MAX, None])) for eid in [MIN, MAX, *range(-30, 30)]]
            rng.shuffle(edges)
            self.db.execute("BEGIN")
            populate(self.db, vs, edges)
            seeds = [rng.choice(vs) for _ in range(1+trial % 8)] + [43]
            targets = [rng.choice(choices) for _ in range(1+trial % 13)]
            targets.extend([targets[0], 43])
            c = None if trial % 2 else Closures(vertices=choices, edges=[e[0] for e in edges])
            for direction in ("out", "in", "either"):
                self.compare(seeds, targets, candidates=c, direction=direction,
                             max_cost=rng.choice([None, 0, 6, 2**80]),
                             edge_tag=TAG if trial % 5 == 0 else None,
                             min_weight=1 if trial % 7 == 0 else None)
            self.db.execute("ROLLBACK")

    def test_witness_tie_and_mixed_namespaces(self):
        # Both routes go through 0. The best owner is the signed minimum,
        # even if it is discovered after another zero-cost path.
        populate(self.db, [MIN, MAX, 0, 5, 6],
                 [(MIN, MAX, 0, TAG, 0), (MAX, MIN, 0, TAG, 0),
                  (0, 0, 5, TAG, 1), (-1, 5, 6, TAG, 0), (1, 0, 6, TAG, 1)])
        c = Closures(vertices=[0, MIN, MAX, 6], edges=[MIN, MAX, 0, -1, 1, 6])
        seeds, goals = [MAX, MAX, MIN], [5, 6, 6, 999]
        report = self.compare(seeds, goals, candidates=c)
        self.assertEqual(report["assigned_before"], 3)
        self.assertEqual(report["protected_before"], 3)
        for row in report["ranking"]:
            closed = Closures(**{("edges" if row["kind"] == "edge" else "vertices"): [row["id"]]})
            ref = graph_impact(self.db, seeds, goals, closures=closed, backup=True, backend="native")
            self.assertEqual(row["lost"], len(ref["lost_targets"]))
            self.assertEqual(row["lost_both"], len(ref["lost_both_targets"]))
            self.assertEqual(row["newly_exposed"], len(ref["newly_exposed_targets"]))
            self.assertEqual(row["changed_source"], ref["changed_source"])
            self.assertEqual(row["extra_cost"], ref["extra_cost"])

    def test_no_graph_or_no_servable_requests(self):
        c = Closures(vertices=[0, MIN, MAX], edges=[MIN, MAX, 0])
        self.assertEqual(self.compare([0], [1], candidates=None)["ranking"], [])
        report = self.compare([0], [1], candidates=c)
        self.assertEqual(report["work"], 14)
        self.assertEqual([r["id"] for r in report["ranking"]], [MIN, 0, MAX] * 2)
        populate(self.db, [0, 1, 2], [])
        self.assertEqual(self.compare([0], [0, 1], candidates=Closures())["assigned_before"], 1)
        self.assertEqual(self.compare([9], [1, 2], candidates=c)["assigned_before"], 0)
        self.assertEqual(self.compare([0], [0, 0, 1], candidates=c)["ranking"][0]["lost"], 2)

    def test_work_cap_and_loops(self):
        populate(self.db, [0, 1], [(0, 0, 0, TAG, 0), (1, 0, 1, TAG, 1),
                                  (2, 0, 1, TAG, None), (3, 0, 8, TAG, -1)])
        # 2 visible vertices, a loop and two directions, 2 seeds, 3 requests.
        args = (self.db, [0, 0], [1, 1, 1])
        for opts, name in ((dict(max_candidates=1), "max_candidates"), (dict(max_rows=5), "max_rows"),
                           (dict(max_work=29), "max_work"), (dict(max_sources=1), "max_sources"),
                           (dict(max_targets=2), "max_targets")):
            with self.assertRaisesRegex(ValueError, name):
                rank_closures(*args, direction="either", backend="native", **opts)
        result = self.compare(*args[1:], direction="either", max_candidates=2, max_rows=6, max_work=30)
        self.assertEqual(result["work"], 30)
        self.assertEqual([r["id"] for r in result["ranking"]], [1, 0])
        self.assertEqual(result, self.compare(*args[1:], direction="either", max_work=2**100))
        self.db.execute("UPDATE graph_edge SET weight=-1 WHERE id=0")
        with self.assertRaisesRegex(ValueError, "negative"):
            rank_closures(*args, candidates=Closures(edges=[0]), backend="native")

    def test_direct_caps_and_statement_reuse(self):
        sql, params = graph_projection(None, None, None, weighted=True)
        run = self.db.graph_closure_impacts
        for opts in (dict(candidates=((2, 1), ())), dict(candidates=((), (2, 2))),
                     dict(candidates=((True,), ())), dict(candidates=((2,), (1,)), max_candidates=1),
                     dict(candidates=([1], ())), dict(max_work=None), dict(max_work=0), dict(max_candidates=False)):
            with self.assertRaises(ValueError):
                run(sql, [1], [1], params=params, **opts)
        for sources, targets in (([], [1]), ([1], []), ([1], None), (count(), [1]), ([1], count())):
            with self.assertRaises(ValueError):
                run(sql, sources, targets, max_sources=3, max_targets=3)
        for bad in ("DELETE FROM graph_vertex RETURNING 0,id,1,1,0", "SELECT 0,0,0,0",
                    "SELECT 0,1,0,0,0 UNION ALL SELECT 0,1,0,0,0"):
            with self.assertRaises(dsadb.Error):
                run(bad, [1], [1])
        self.assertEqual(run(sql, [1], [1], candidates=((), ())), (0, 0, 2, []))

    def test_autoselection_never_rereads_on_error(self):
        class Probe:
            reads = 0

            def graph_closure_impacts(self, *args, **kwargs):
                self.reads += 1
                raise RuntimeError("native error")

            def execute(self, *args):
                raise AssertionError("unexpected fallback")

        db = Probe()
        with self.assertRaisesRegex(RuntimeError, "native error"):
            rank_closures(db, [1], [2])
        self.assertEqual(db.reads, 1)
        with self.assertRaises(RuntimeError):
            rank_closures(object(), [1], [2], backend="native")

    def test_aggregate_beyond_64_bits(self):
        # Closing the direct shortcut forces 100,000 maximum-weight edges.
        sql = ("SELECT 0,value,0,0,0 FROM generate_series(0,100000) UNION ALL "
               "SELECT 1,value,value,value+1,2147483647 FROM generate_series(0,99999) UNION ALL "
               "SELECT 1,-1,0,100000,0")
        with dsadb.connect(memory_limit=96 << 20) as db:
            args = (sql, [0], [100000] * 100000)
            opts = dict(candidates=((), (-1,)), max_rows=200002)
            db.timeout = 1e-9
            with self.assertRaises(dsadb.Error) as ex:
                db.graph_closure_impacts(*args, **opts)
            self.assertEqual(ex.exception.sqlstate, "57014")
            db.timeout = None
            expected = 100000 * 100000 * MAX
            self.assertGreater(expected, 2**64)
            self.assertEqual(db.graph_closure_impacts(*args, **opts),
                             (100000, 0, 600006, [("edge", -1, 0, 0, 0, 0, 100000, expected)]))

    def test_budget_and_retry(self):
        sql = "SELECT 0,value,0,0,0 FROM generate_series(1,?)"
        with dsadb.connect(memory_limit=1 << 20) as db:
            with self.assertRaises(dsadb.Error) as ex:
                db.graph_closure_impacts(sql, [1], [1], params=[20000])
            self.assertEqual(ex.exception.status, "LIMIT")
            self.assertEqual(db.graph_closure_impacts(sql, [1], [1], params=[2]), (1, 0, 4, []))

    def test_report_and_thresholds(self):
        script = Path(__file__).resolve().parents[1] / "examples" / "graph_risk.py"

        def report(*args, backend="native", code=0):
            p = subprocess.run([sys.executable, "-B", str(script), "--demo-network", "--backend", backend,
                                "--html", *args], text=True, capture_output=True)
            self.assertEqual(p.returncode, code, p.stderr)
            return p.stdout

        html = report()
        self.assertEqual(html, report(backend="python"))
        self.assertIn("Closing <b>Road 26</b>", html)
        self.assertEqual(html.count("<details "), 116)
        self.assertNotIn("<script", html)
        self.assertNotIn("10000", html)
        self.assertEqual(report("--edge", "6", "--require-no-loss"),
                         report("--edge", "6", "--preserve-backups", code=3))
        self.assertEqual(report("--edge", "26", "--require-no-loss", code=3),
                         report("--edge", "26", "--preserve-backups"))
        self.assertIn("Road 10", report("--edge", "10", "--preserve-backups", code=3))
        empty = rank_closures(self.db, [1], [1], candidates=Closures())
        self.assertIn("No candidates to rank", render_risk(empty))

    def test_snapshot_and_demo_command(self):
        script = Path(__file__).resolve().parents[1] / "examples" / "graph_risk.py"

        def run(*args, code=0):
            p = subprocess.run([sys.executable, "-B", str(script), *args], text=True, capture_output=True)
            self.assertEqual(p.returncode, code, p.stderr)
            if code == 1:
                self.assertFalse(p.stdout)
            return p.stdout

        self.assertEqual(run("--demo-network", "--backend", "native"),
                         run("--demo-network", "--backend", "python"))
        with tempfile.TemporaryDirectory() as work:
            snapshot = Path(work) / "roads.dsix"
            with dsadb.connect() as db:
                demo_network(db)
                db.save_indexed(snapshot)
            batch = Path(work) / "requests.txt"
            batch.write_text("10000\n10001\n10001\n", encoding="utf-8")
            args = ("--snapshot", str(snapshot), "--source", "101", "--target-file", str(batch),
                    "--vertex", "101", "--require-no-loss")
            self.assertEqual(run(*args, "--backend", "native", code=3),
                             run(*args, "--backend", "python", code=3))
            run(*args, "--backend", "native", "--max-work", "1", code=1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
