"""Check path multiplicities against an independent edge-by-edge enumerator."""
import importlib.util
import itertools
from pathlib import Path
import random
import sqlite3
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "examples"))
from graph_paths import DDL, paths, path_query


def enumerate_paths(vertices, edges, start, lo, hi, *, direction="out", mode="walk",
                    edge_tag=None, target_tag=None, min_weight=None):
    answers = []

    def step(v, seen, taken, result):
        if v not in vertices:
            return
        if len(taken) >= lo and (target_tag is None or vertices[v] == target_tag):
            answers.append(result)
        if len(taken) == hi:
            return
        for eid, src, dst, tag, weight in edges:
            if edge_tag is not None and tag != edge_tag:
                continue
            if min_weight is not None and (weight is None or weight < min_weight):
                continue
            if direction != "in" and v == src:
                other = dst
            elif direction != "out" and v == dst:
                other = src
            else:
                continue
            if mode == "trail" and eid in taken or mode == "acyclic" and other in seen:
                continue
            step(other, seen + (other,), taken + (eid,), result + (eid, other))

    step(start, (start,), (), (start,))
    return sorted(answers, key=lambda p: (len(p), p))


def exercise(db, name):
    comparisons, total = 0, 0
    vertices = {1: "A", 2: "B", 3: None, 4: "isolated"}
    edges = [(10, 1, 2, "sells", 4), (11, 1, 2, "sells", None), (12, 2, 1, "sells", 5),
             (13, 2, 2, "loop", 3), (14, 2, 3, "sells", 1), (15, 3, 1, None, 2),
             (16, 1, 99, "dangling", 3)]
    for sql in DDL:
        db.execute(sql)
    for vertex in vertices.items():
        db.execute("INSERT INTO graph_vertex VALUES(?,?)", vertex)
    insert = "INSERT INTO graph_edge VALUES(?,?,?,?,?)"
    for edge in reversed(edges):
        db.execute(insert, edge)
    # The hand-written multiset pins edge identity and the two return walks.
    expected = [(1, eid, 2, other, dest) for eid in (10, 11)
                for other, dest in ((12, 1), (13, 2), (14, 3))]
    assert paths(db, 1, 2, 2) == expected
    assert paths(db, 2, 1, 1, direction="either").count((2, 13, 2)) == 1
    assert paths(db, 1, 1, 1, min_weight=2) == [(1, 10, 2)]
    assert paths(db, 4, 0, 3) == [(4,)]
    assert paths(db, 99, 0, 3) == []
    assert paths(db, 1, target_tag="A' OR 'a'='a") == []

    def compare(start, lo, hi, **options):
        nonlocal comparisons, total
        expected = enumerate_paths(vertices, edges, start, lo, hi, **options)
        got = paths(db, start, lo, hi, **options)
        assert got == expected, (name, start, lo, hi, options, got[:15], expected[:15])
        comparisons += 1
        total += len(got)

    for direction, mode, root in itertools.product(("out", "in", "either"),
                                                    ("walk", "trail", "acyclic"), (1, 2, 3)):
        compare(root, 0, 3, direction=direction, mode=mode)
        compare(root, 1, 2, direction=direction, mode=mode, edge_tag="sells",
                min_weight=2, target_tag="B")
    before = paths(db, 1, 0, 3)
    db.execute("BEGIN")
    db.execute("DELETE FROM graph_vertex WHERE id=2")
    assert paths(db, 1, 0, 3) == [(1,)]
    db.execute("ROLLBACK")
    assert paths(db, 1, 0, 3) == before
    db.execute("UPDATE graph_vertex SET tag='B' WHERE id=3")
    vertices[3] = "B"
    db.execute("DELETE FROM graph_edge WHERE id=10")
    edges.pop(0)
    compare(1, 0, 3, target_tag="B")
    rng = random.Random(901)
    for eid in range(17, 26):
        edge = (eid, rng.randint(1, 4), rng.randint(1, 4), "sells", rng.randint(0, 4))
        edges.append(edge)
        db.execute(insert, edge)
        compare(rng.randint(1, 4), 2, 3, mode="trail", direction="either", min_weight=1)
    db.close()
    print(f"{name} passed {comparisons} multiset comparisons covering {total} paths")


for invalid in ({"lo": -1}, {"hi": 4}, {"lo": 2, "hi": 1}, {"lo": 0.1},
                {"mode": "shortest"}, {"direction": "bad"}):
    try:
        path_query(1, **invalid)
    except ValueError:
        continue
    raise AssertionError(invalid)
exercise(sqlite3.connect(":memory:", isolation_level=None), "SQLite")
if len(sys.argv) > 1:
    spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    exercise(module.connect(), "DSADB")
