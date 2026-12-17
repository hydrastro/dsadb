"""One transaction shared by SQL, native graph, exact search, and KV."""
from collections import deque
from pathlib import Path
import json
import math
import random
import tempfile

import dsadb


PROJECTION = """SELECT 0, id, 0, 0 FROM item
                UNION ALL SELECT 1, id, src, dst FROM edge WHERE active"""
SEARCH = """SELECT id, embedding <-> ? AS dist FROM item
            WHERE to_tsvector('simple', body) @@ to_tsquery('simple', 'bike')
              AND ST_Within(ST_GeomFromText(site,4326),
                            ST_MakeEnvelope(10,40,20,50,4326))
            ORDER BY dist, id"""
IDS = tuple(range(1, 9))
ARCS = ((1, 2), (1, 3), (2, 4), (3, 5), (5, 6), (6, 8), (2, 7), (8, 1))
VECTOR = (0.0, 0.0, 0.0)


def seed(db):
    db.execute("CREATE TABLE item(id INT PRIMARY KEY, body TEXT, site TEXT, embedding VECTOR(3), metadata TEXT)")
    db.execute("CREATE TABLE edge(id INT PRIMARY KEY, src INT, dst INT, active BOOLEAN)")
    db.execute("CREATE TABLE stock(id INT PRIMARY KEY, n INT CHECK(n >= 0))")
    db.execute("CREATE INDEX item_terms ON item USING GIN (to_tsvector('simple', body))")
    db.execute("CREATE INDEX item_sites ON item USING rtree (ST_GeomFromText(site,4326))")
    docs = {i: ("bike" if i % 3 else "car", (10 + i, 42), (float(i % 3), 0.0, 0.0))
            for i in IDS}
    stock = {i: i % 4 for i in IDS}
    enabled = {i: True for i in IDS}
    db.executemany("INSERT INTO item VALUES(?,?,?,?,?)",
                   [(i, s, "POINT(%d %d)" % xy, list(v), json.dumps({"length": len(s)}))
                    for i, (s, xy, v) in docs.items()])
    db.executemany("INSERT INTO edge VALUES(?,?,?,?)",
                   [(i, *ARCS[i-1], enabled[i]) for i in IDS])
    db.executemany("INSERT INTO stock VALUES(?,?)", list(stock.items()))
    return docs, stock, enabled


def oracle(docs, stock, enabled):
    outgoing = {node: [] for node in IDS}
    for i, (src, dst) in enumerate(ARCS, 1):
        if enabled[i]:
            outgoing[src].append(dst)
    distances = {1: 0}
    queue = deque([1])
    while queue:
        node = queue.popleft()
        for dst in outgoing[node]:
            if dst not in distances:
                distances[dst] = distances[node] + 1
                queue.append(dst)
    prerequisites = {node: set() for node in IDS}
    for src, targets in outgoing.items():
        for dst in targets:
            prerequisites[dst].add(src)
    layers = []
    while True:
        ready = sorted(node for node, deps in prerequisites.items() if not deps)
        if not ready:
            break
        layers.append(ready)
        for node in ready:
            del prerequisites[node]
        for deps in prerequisites.values():
            deps.difference_update(ready)
    ranks = []
    for i, (text, (x, y), vector) in docs.items():
        if "bike" in text.split() and 10 < x < 20 and 40 < y < 50:
            ranks.append((i, math.hypot(*vector)))
    ranks.sort(key=lambda pair: (pair[1], pair[0]))
    picks = [i for i, _ in ranks if i in distances and stock[i] > 0][:3]
    return [distances.get(i) for i in IDS], ranks, picks, layers, sorted(prerequisites), outgoing


def observe(db, docs, stock, enabled, *, paged=False):
    expected_hops, expected_ranks, expected_picks, layers, blocked, outgoing = oracle(docs, stock, enabled)
    hops = db.graph_distances(PROJECTION, [(1, i) for i in IDS])
    assert hops == expected_hops, (hops, expected_hops)
    got_layers, got_blocked, cycle = db.graph_topology(PROJECTION)
    assert (got_layers, got_blocked) == (layers, blocked), (got_layers, got_blocked, layers, blocked)
    if blocked:
        assert cycle and cycle[0] == cycle[-1] and len(cycle) >= 2, cycle
        assert all(dst in outgoing[src] for src, dst in zip(cycle, cycle[1:])), cycle
    else:
        assert cycle is None, cycle
    assert db.execute("""SELECT id, JSON_VALUE(metadata,'$.length' RETURNING INTEGER),
                         JSON_EXISTS(metadata,'$.length') FROM item ORDER BY id""") == [
        (i, len(docs[i][0]), True) for i in IDS
    ]
    inv = db.kv("stock", "id", "n")
    available = inv.get_many(IDS)
    assert available == [stock[i] for i in IDS], available
    assert db.execute("SELECT id,n FROM stock ORDER BY id") == sorted(stock.items())
    for profile in ((None,) if paged else (("off", 0), ("on", 0), ("on", 64))):
        if profile is not None:
            hybrid, recheck = profile
            db.execute(f"SET hybrid_search={hybrid}")
            db.execute(f"SET hybrid_spatial_recheck_rows={recheck}")
        got = db.execute(SEARCH, (list(VECTOR),))
        assert got == expected_ranks, (profile, got, expected_ranks)
        picks = [i for i, _ in got if hops[i-1] is not None and available[i-1] > 0][:3]
        assert picks == expected_picks, (profile, picks, expected_picks)


def alter(db, model, rng, epoch):
    docs, stock, enabled = model
    i, j, k = (rng.choice(IDS) for _ in range(3))
    text = rng.choice(("steering bike", "car", "bike rack"))
    xy = (rng.choice((10, 11, 12, 19, 20)), rng.choice((41, 42, 50)))
    vector = (float(rng.randrange(-4, 5)), 0.0, 0.0)
    docs[i] = text, xy, vector
    db.execute("UPDATE item SET body=?,site=?,embedding=?,metadata=? WHERE id=?",
               (text, "POINT(%d %d)" % xy, list(vector), json.dumps({"length": len(text)}), i))
    stock[j] = rng.randrange(6)
    if epoch % 2:
        db.kv("stock", "id", "n").put(j, stock[j])
    else:
        db.execute("UPDATE stock SET n=? WHERE id=?", (stock[j], j))
    enabled[k] = not enabled[k]
    db.execute("UPDATE edge SET active=? WHERE id=?", (enabled[k], k))


def copy_model(model):
    return tuple(part.copy() for part in model)


def exercise(root=None):
    rng = random.Random(20261216)
    opts = {"live": str(root / "inventory")} if root is not None else {}
    db = dsadb.connect(**opts)
    checks = 0

    def check(model, *, paged=False):
        nonlocal checks
        observe(db, *model, paged=paged)
        checks += 1

    try:
        model = seed(db)
        check(model)
        for epoch in range(24):
            before = copy_model(model)
            db.execute("BEGIN")
            alter(db, model, rng, epoch)
            check(model)
            middle = copy_model(model)
            db.execute("SAVEPOINT candidate")
            alter(db, model, rng, epoch + 1)
            check(model)
            if epoch % 6 == 0:
                try:
                    db.kv("stock", "id", "n").put(1, -1)
                except dsadb.Error as exc:
                    assert exc.sqlstate == "23514", exc
                else:
                    raise AssertionError("invalid KV update bypassed the SQL CHECK")
                check(model)
            if epoch % 2 == 0:
                db.execute("ROLLBACK TO candidate")
                model = middle
                check(model)
            db.execute("RELEASE candidate")
            if epoch % 3 == 0:
                db.execute("ROLLBACK")
                model = before
            else:
                db.execute("COMMIT")
            check(model)
            if root is not None and epoch % 6 == 5:
                db.close()
                db = dsadb.connect(**opts)
                db.integrity_check()
                check(model)
        if root is not None:
            snapshot = str(root / "inventory.snap")
            db.save_indexed(snapshot)
            for option in ("load", "snapshot"):
                db.close()
                db = dsadb.connect(**{option: snapshot})
                check(model, paged=option == "snapshot")
    finally:
        db.close()
    return checks


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        memory = exercise()
        disk = exercise(Path(tmp))
    print(f"Multimodel atomic visibility: {memory} resident-memory and {disk} "
          "live/reopened/snapshot states agreed with graph, ranking and KV oracles")
