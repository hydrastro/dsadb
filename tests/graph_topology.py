"""Differential checks for one-read native dependency rounds and cycle witnesses."""
from itertools import product
from pathlib import Path
import random
from tempfile import TemporaryDirectory
import unittest

import dsadb


GRAPH = """SELECT 1 AS kind,id,src,dst FROM edges WHERE id>=?
           UNION ALL SELECT 0,id,0,0 FROM vertices"""
BACKWARDS = "SELECT * FROM (" + GRAPH + ") AS g ORDER BY 1 DESC,2 DESC"
MIN, MAX = -(2**31), 2**31-1


def oracle(vertices, edges, closures=()):
    """Repeatedly recompute the frontier from the remaining induced graph."""
    hidden, removed = (map(set, closures) if closures else (set(), set()))
    remaining = set(vertices) - hidden
    arcs = {(a, b) for eid, a, b in edges if eid not in removed and a in remaining and b in remaining}
    layers = []
    while remaining:
        destinations = {b for a, b in arcs if a in remaining}
        ready = remaining - destinations
        if not ready:
            break
        layers.append(sorted(ready))
        remaining -= ready
    return layers, sorted(remaining), arcs


def schema(db):
    db.execute("CREATE TABLE vertices(id INTEGER PRIMARY KEY)")
    db.execute("CREATE TABLE edges(id INTEGER PRIMARY KEY, src INTEGER, dst INTEGER)")


def load(db, vertices, edges):
    db.executemany("INSERT INTO vertices VALUES (?)", ((v,) for v in vertices))
    db.executemany("INSERT INTO edges VALUES (?,?,?)", edges)


class GraphTopology(unittest.TestCase):
    def assert_topology(self, actual, vertices, edges, removed=()):
        layers, blocked, witness = actual
        want, rest, arcs = oracle(vertices, edges, removed)
        self.assertEqual((layers, blocked), (want, rest))
        if not blocked:
            self.assertIsNone(witness)
        else:
            self.assertIsInstance(witness, tuple)
            self.assertGreaterEqual(len(witness), 2)
            self.assertEqual(witness[0], witness[-1])
            self.assertEqual(witness[0], min(witness))
            self.assertEqual(len(set(witness)), len(witness)-1)
            self.assertLessEqual(set(witness), set(blocked))
            self.assertTrue(all(arc in arcs for arc in zip(witness, witness[1:])))

    def test_examples(self):
        with dsadb.connect() as db:
            schema(db)
            self.assertEqual(db.graph_topology(GRAPH, (MIN,)), ([], [], None))
            vs = [MIN, -9, 0, 3, 5, 6, 8, 9, MAX]
            es = [(1, 0, 3), (2, 0, 3), (3, 3, 5), (4, 5, 0), (5, 5, -9),
                  (6, 9, 9), (7, 6, 8), (8, 8, MAX), (9, 101, MIN), (10, 0, 99)]
            load(db, reversed(vs), reversed(es))
            before = db.graph_topology(GRAPH, (MIN,))
            self.assertEqual(before, ([[MIN, 6], [8], [MAX]], [-9, 0, 3, 5, 9], (0, 3, 5, 0)))
            after = db.graph_topology(BACKWARDS, (MIN,), closures=((9,), (4,)))
            self.assertEqual(after, ([[MIN, 0, 6], [3, 8], [5, MAX], [-9]], [], None))
            self.assertEqual(db.graph_topology(GRAPH, (MIN,)), before)
            with self.assertRaises(ValueError):
                db.graph_topology(GRAPH, (MIN,), max_rows=len(vs)+len(es)-1, closures=((9,), (4,)))
            self.assertEqual(db.graph_topology(GRAPH, (MIN,), max_rows=len(vs)+len(es)), before)

    def test_every_three_vertex_directed_graph(self):
        vs = [-10, 1, 4000]
        arcs = list(product(vs, repeat=2))  # self-loops included
        rng = random.Random(1344)
        with dsadb.connect() as db:
            schema(db)
            db.executemany("INSERT INTO vertices VALUES (?)", ((v,) for v in vs))
            for mask in range(1 << len(arcs)):
                es = [(idx-4, *arc) for idx, arc in enumerate(arcs) if mask & (1 << idx)]
                rng.shuffle(es)
                with self.subTest(mask=mask):
                    db.execute("BEGIN")
                    db.executemany("INSERT INTO edges VALUES (?,?,?)", es)
                    actual = db.graph_topology(GRAPH, (MIN,))
                    self.assert_topology(actual, vs, es)
                    self.assertEqual(actual, db.graph_topology(BACKWARDS, (MIN,)))
                    db.execute("ROLLBACK")

    def test_random_multigraphs_and_closures(self):
        rng = random.Random(8713)
        vs = rng.sample(range(-10000, 10000), 48)
        with dsadb.connect() as db:
            schema(db)
            db.executemany("INSERT INTO vertices VALUES (?)", ((v,) for v in vs))
            for iteration in range(80):
                candidates = vs + [10002, -10002]
                es = [(k, rng.choice(candidates), rng.choice(candidates))
                      for k in rng.sample(range(-950, 950), 24+iteration)]
                removed = (tuple(sorted(rng.sample(vs, 8))), tuple(sorted(p[0] for p in rng.sample(es, 10))))
                db.execute("BEGIN")
                db.executemany("INSERT INTO edges VALUES (?,?,?)", es)
                self.assert_topology(db.graph_topology(GRAPH, (MIN,), closures=removed),
                                     vs, es, removed)
                db.execute("ROLLBACK")

    def test_errors_leave_connection_usable(self):
        with dsadb.connect() as db:
            for bad in ("SELECT 0,1,1", "SELECT 0,1,0,'bad'", "SELECT 2,1,1,1",
                        "SELECT 1,1,0,CAST(NULL AS INTEGER)",
                        "SELECT 1,9,0,0 UNION ALL SELECT 1,9,2,2",
                        "SELECT 0,9,0,0 UNION ALL SELECT 0,9,0,0"):
                with self.assertRaises(dsadb.Error):
                    db.graph_topology(bad)
            with self.assertRaises(dsadb.Error) as ex:
                db.graph_topology("SELECT 0,1,1,1 WHERE 1=?")
            self.assertEqual(ex.exception.sqlstate, "07001")
            with self.assertRaises(ValueError):
                db.graph_topology("SELECT 0,1,1,1", closures=((True,), ()))
            self.assertEqual(db.graph_topology("SELECT 0,1,1,1"), ([[1]], [], None))

    def test_deep_sparse_and_limit_recovery(self):
        # Wide allocation differences exercise both sparse map and budgeted fallback.
        # The ring also forbids a recursive implementation with one frame per vertex.
        ordered_ids = range(-4096*127, 4096*127, 127)
        query = """
            SELECT 0,value*127,0,0 FROM generate_series(-4096,4095)
            UNION ALL
            SELECT 1,value,value*127,(value+1)*127 FROM generate_series(-4096,4094)
            UNION ALL
            SELECT 1,5000,4095*127,-4096*127
        """
        for limit in (1536*1024, 16*1024*1024):
            with dsadb.connect(memory_limit=limit) as db:
                layers, blocked, witness = db.graph_topology(query)
                self.assertEqual(layers, [])
                self.assertEqual(blocked, list(ordered_ids))
                self.assertEqual(witness, (*ordered_ids, ordered_ids[0]))
                self.assertEqual(db.graph_topology(query, closures=((), (5000,))),
                                 ([[v] for v in ordered_ids], [], None))
        with dsadb.connect(memory_limit=256*1024) as db:
            with self.assertRaises(dsadb.Error):
                db.graph_topology(query)
            self.assertEqual(db.graph_topology("SELECT 0,1,1,1"), ([[1]], [], None))

    def test_role_visibility_and_revoke(self):
        with dsadb.connect() as db:
            schema(db)
            load(db, [0, 1, 2], [(1, 0, 1), (2, 1, 2), (3, 2, 0)])
            self.assertEqual(db.graph_topology(GRAPH, (MIN,)), ([], [0, 1, 2], (0, 1, 2, 0)))
            db.execute("CREATE ROLE ann")
            db.execute("GRANT SELECT ON vertices TO ann")
            db.execute("GRANT SELECT ON edges TO ann")
            db.execute("ALTER TABLE vertices ENABLE ROW LEVEL SECURITY")
            db.execute("CREATE POLICY skip_one ON vertices USING (id<>1)")
            db.execute("SET SESSION AUTHORIZATION ann")
            # Edges touching the hidden vertex must not imply a cycle.
            self.assertEqual(db.graph_topology(GRAPH, (MIN,)), ([[2], [0]], [], None))
            db.execute("SET SESSION AUTHORIZATION DEFAULT")
            db.execute("REVOKE SELECT ON edges FROM ann")
            db.execute("SET SESSION AUTHORIZATION ann")
            with self.assertRaises(dsadb.Error) as ex:
                db.graph_topology(GRAPH, (MIN,))
            self.assertEqual(ex.exception.sqlstate, "42501")

    def test_pinned_live_read(self):
        with TemporaryDirectory() as folder:
            live = Path(folder) / "db"
            with dsadb.connect(live=str(live)) as initial:
                schema(initial)
                load(initial, [0, 1, 2], [(1, 0, 1), (2, 1, 2)])
                initial.vacuum_indexed()
            with dsadb.connect(live=str(live), paged_write=True, write_memory=32) as writer:
                with dsadb.connect(live=str(live), reader=True) as reader:
                    self.assertEqual(reader.graph_topology(GRAPH, (MIN,)), ([[0], [1], [2]], [], None))
                    writer.execute("INSERT INTO edges VALUES (3,2,0)")
                    self.assertEqual(reader.graph_topology(GRAPH, (MIN,)), ([[0], [1], [2]], [], None))
                with dsadb.connect(live=str(live), reader=True) as reader:
                    self.assertEqual(reader.graph_topology(GRAPH, (MIN,)), ([], [0, 1, 2], (0, 1, 2, 0)))


if __name__ == "__main__":
    unittest.main()
