"""Portable component tests plus DSADB-specific visibility checks.

Run with no arguments for SQLite, or pass the compiled dsadb extension as
in tests/graph_traversal.py to exercise both engines.
"""
from collections import deque
from contextlib import closing
import importlib.util
from pathlib import Path
import random
import sqlite3
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from examples.graph_components import component_labels, weakly_connected_components as components
from examples.graph_paths import DDL

MIN, MAX = -(2**31), 2**31-1
TAG = "rail' OR 1=1 --"
FILTERS = [(None, None), ("rail", None), (None, 0), ("rail", 2),
           ("bus", -1), ("", None), (TAG, 0), ("absent", None)]


def oracle(vertices, edges, tag=None, minimum=None):
    """Undirected BFS over the input model. Independent of SQL and union-find."""
    neighbors = {v: set() for v in vertices}
    for _, a, b, label, weight in edges:
        if a not in neighbors or b not in neighbors:
            continue
        if tag is not None and tag != label:
            continue
        if minimum is not None and (weight is None or weight < minimum):
            continue
        neighbors[a].add(b)
        neighbors[b].add(a)
    seen = set()
    result = []
    for start in vertices:
        if start in seen:
            continue
        group = {start}
        queue = deque([start])
        while queue:
            for other in neighbors[queue.popleft()] - group:
                group.add(other)
                queue.append(other)
        seen.update(group)
        smallest = min(group)
        result.extend((v, smallest) for v in group)
    return sorted(result)


def populate(db, vertices, edges):
    db.executemany("INSERT INTO graph_vertex VALUES(?,NULL)", [(v,) for v in vertices])
    db.executemany("INSERT INTO graph_edge VALUES(?,?,?,?,?)", edges)


class ProjectionTests(unittest.TestCase):
    def test_interleaving(self):
        rows = [(1, 0, MIN, MAX), (1, 9, 0, 7), (0, 0, None, None),
                (1, 1, MIN, 0), (0, MIN, 0, 0), (1, 2, MAX, MAX),
                (0, MAX, 0, 0), (1, 3, 7, 42), (0, 42, None, None)]
        rng = random.Random(743)
        for _ in range(50):
            rng.shuffle(rows)
            self.assertEqual(component_labels(iter(rows)), [(MIN, MIN), (0, MIN), (42, 42), (MAX, MIN)])

    def test_invalid_rows(self):
        for row in [(1, 0, 1), (2, 0, 1, 2), (None, 0, 1, 2), (0, None, 1, 2),
                    (0, True, 0, 0), (1, 1, None, 0), (1, 1, 0, None),
                    (1, 0, "0", 1), (1, 1, MAX+1, 0), (0, MIN-1, 0, 0)]:
            with self.subTest(row=row), self.assertRaises(ValueError):
                component_labels([row])
        for kind in (0, 1):
            with self.assertRaises(ValueError):
                component_labels([(kind, 5, 0, 1), (kind, 5, 2, 3)])

    def test_one_bound_statement(self):
        calls = []

        class Spy:
            def execute(self, sql, params):
                calls.append((sql, tuple(params)))
                return [(0, 3, None, None)]

        self.assertEqual(components(Spy(), edge_tag=TAG, min_weight=-1), [(3, 3)])
        self.assertEqual(len(calls), 1)
        sql, params = calls[0]
        self.assertEqual(params, (TAG, -1))
        self.assertNotIn(TAG, sql)
        self.assertEqual(sql.count("?"), 2)
        self.assertNotIn(";", sql)


class Portable:
    def setUp(self):
        self.db = self.connect()
        self.addCleanup(self.db.close)
        for statement in DDL:
            self.db.execute(statement)

    def test_disconnected_and_filters(self):
        self.assertEqual(components(self.db), [])
        vertices = [MAX, 7, 0, -4, MIN, 11]
        edges = [(MIN, 0, -4, "rail", None), (-1, 0, -4, "rail", 2),
                 (2, -4, 0, "rail", 3), (3, 0, 7, "bus", 1),
                 (4, 7, -4, "bus", -2), (5, MIN, MIN, "rail", 0),
                 (6, 11, MAX, TAG, 0), (7, MAX, 999, None, 0), (8, 999, 7, None, 0)]
        populate(self.db, vertices, edges)
        self.assertEqual(components(self.db), [(MIN, MIN), (-4, -4), (0, -4),
                                               (7, -4), (11, 11), (MAX, 11)])
        for tag, weight in FILTERS:
            self.assertEqual(components(self.db, edge_tag=tag, min_weight=weight),
                             oracle(vertices, edges, tag, weight))

    def test_mutations(self):
        db = self.db
        populate(db, [1, 2, 3, 4], [(1, 1, 2, "rail", 2), (2, 3, 2, "rail", 3)])
        original = [(1, 1), (2, 1), (3, 1), (4, 4)]
        self.assertEqual(components(db), original)
        db.execute("BEGIN")
        db.execute("INSERT INTO graph_edge VALUES(3,4,3,'rail',1)")
        self.assertEqual(components(db), [(1, 1), (2, 1), (3, 1), (4, 1)])
        db.execute("SAVEPOINT s")
        db.execute("DELETE FROM graph_vertex WHERE id=2")
        self.assertEqual(components(db), [(1, 1), (3, 3), (4, 3)])
        db.execute("ROLLBACK TO s")
        db.execute("UPDATE graph_edge SET tag='bus' WHERE id=1")
        self.assertEqual(components(db, edge_tag="rail"), [(1, 1), (2, 2), (3, 2), (4, 2)])
        db.execute("ROLLBACK")
        self.assertEqual(components(db), original)
        db.execute("DELETE FROM graph_edge WHERE id=1")
        self.assertEqual(components(db), [(1, 1), (2, 2), (3, 2), (4, 4)])

    def test_random(self):
        rng = random.Random(81371)
        db = self.db
        for trial in range(64):
            vertices = rng.sample([MIN, 0, MAX, *range(-12, 0), *range(1, 13)], rng.randrange(28))
            ids = rng.sample(range(-100, 100), rng.randrange(75))
            pool = vertices + [77, 88]
            edges = [(i, rng.choice(pool), rng.choice(pool), rng.choice([None, "rail", "bus", "", TAG]),
                      rng.choice([None, -1, 0, 2, 4])) for i in ids]
            for order in range(2):
                db.execute("BEGIN")
                populate(db, vertices, edges)
                for tag, weight in FILTERS:
                    with self.subTest(trial=trial, order=order, tag=tag, minimum=weight):
                        self.assertEqual(components(db, edge_tag=tag, min_weight=weight),
                                         oracle(vertices, edges, tag, weight))
                db.execute("ROLLBACK")
                rng.shuffle(vertices)
                rng.shuffle(edges)


class SQLite(Portable, unittest.TestCase):
    def connect(self):
        return sqlite3.connect(":memory:", isolation_level=None)


class DSADB(Portable, unittest.TestCase):
    def connect(self):
        return dsadb.connect()

    def test_permissions(self):
        db = self.db
        # Both incident edges of hidden vertex 2 are visible. A separate
        # direct edge between the two remaining groups is itself hidden.
        populate(db, [1, 2, 3, 4, 5], [(1, 1, 2, "x", 1), (2, 2, 3, "x", 1),
                                        (3, 1, 3, "x", 1), (4, 4, 3, "x", 1)])
        for sql in ("CREATE ROLE ann", "GRANT SELECT ON graph_vertex TO ann",
                    "GRANT SELECT ON graph_edge TO ann", "ALTER TABLE graph_vertex ENABLE ROW LEVEL SECURITY",
                    "ALTER TABLE graph_edge ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY vs ON graph_vertex USING (id<>2)",
                    "CREATE POLICY es ON graph_edge USING (id<>3)"):
            db.execute(sql)
        owner = [(1, 1), (2, 1), (3, 1), (4, 1), (5, 5)]
        limited = [(1, 1), (3, 3), (4, 3), (5, 5)]
        self.assertEqual(components(db), owner)
        db.execute("SET SESSION AUTHORIZATION ann")
        self.assertEqual(components(db), limited)
        self.assertEqual(components(db, edge_tag="x", min_weight=1), limited)
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        self.assertEqual(components(db), owner)
        for table in ("graph_edge", "graph_vertex"):
            db.execute(f"REVOKE SELECT ON {table} FROM ann")
            db.execute("SET SESSION AUTHORIZATION ann")
            with self.assertRaises(dsadb.Error) as error:
                components(db)
            self.assertEqual(error.exception.sqlstate, "42501")
            db.execute("SET SESSION AUTHORIZATION DEFAULT")
            db.execute(f"GRANT SELECT ON {table} TO ann")
            db.execute("SET SESSION AUTHORIZATION ann")
            self.assertEqual(components(db), limited)
            db.execute("SET SESSION AUTHORIZATION DEFAULT")


class PinnedReader(unittest.TestCase):
    def test_old_writer_fresh(self):
        n = 1200
        with tempfile.TemporaryDirectory() as work:
            folder = str(Path(work) / "graph")
            with closing(dsadb.connect(live=folder)) as db:
                db.execute("BEGIN")
                for statement in DDL:
                    db.execute(statement)
                populate(db, range(n + 1), [(i, i, i+1, None, 1) for i in range(n)])
                db.execute("COMMIT")
                db.vacuum_indexed()
            whole = [(i, 0) for i in range(n + 1)]
            split = [(i, 0 if i < 600 else 601) for i in range(n + 1) if i != 600]
            with dsadb.connect(live=folder, paged_write=True, write_memory=32) as writer:
                with dsadb.connect(live=folder, reader=True) as old:
                    self.assertEqual(components(old), whole)
                    writer.execute("BEGIN")
                    writer.execute("DELETE FROM graph_vertex WHERE id=600")
                    self.assertEqual(components(writer), split)
                    self.assertEqual(components(old), whole)
                    writer.execute("COMMIT")
                    self.assertEqual(components(old), whole)
                    with dsadb.connect(live=folder, reader=True) as fresh:
                        self.assertEqual(components(fresh), split)
                        writer.execute("INSERT INTO graph_edge VALUES(-1,601,599,NULL,2)")
                        merged = [(i, 0) for i in range(n + 1) if i != 600]
                        self.assertEqual(components(writer), merged)
                        self.assertEqual(components(fresh), split)
                        self.assertEqual(components(old), whole)
            with dsadb.connect(live=folder, reader=True) as reopened:
                self.assertEqual(components(reopened), merged)


if __name__ == "__main__":
    if len(sys.argv) > 1:
        spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
        dsadb = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(dsadb)
    else:
        DSADB = unittest.skip("pass the DSADB Python extension path")(DSADB)
        PinnedReader = unittest.skip("requires DSADB")(PinnedReader)
    unittest.main(argv=[sys.argv[0]], verbosity=2)
